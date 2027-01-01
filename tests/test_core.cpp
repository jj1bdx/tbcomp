// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
// Tests the algorithm directly: no host and no plugin SDK.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

#include "../src/core/parameters.h"
#include "check.h"

struct Stereo {
  std::vector<float> l, r;
};

struct Setup {
  double sample_rate = 48000.0;
  double lookahead_ms = 5.0;
  int peak_window = 0; // 0: the default length; 1: the loop of the paper
  int block = 512;
  bool in_place = false;
};
// The gain loop alone: no delay and no peak hold.
static constexpr Setup kLoopOnly{.lookahead_ms = 0.0, .peak_window = 1};

static constexpr double kInfinity = std::numeric_limits<double>::infinity();

static void process(dsp::Compressor &c, const Stereo &in, Stereo &out,
                    int begin, int end, int block) {
  for (int i = begin; i < end; i += block) {
    const float *ip[] = {&in.l[i], &in.r[i]};
    float *op[] = {&out.l[i], &out.r[i]};
    c.process(ip, op, std::min(block, end - i));
  }
}

static Stereo run(const dsp::CompressorParams &p, const Stereo &in,
                  const Setup &s = {}) {
  dsp::Compressor c;
  c.set_params(p);
  c.prepare(s.sample_rate, s.lookahead_ms, s.peak_window);
  Stereo out = in;
  process(c, s.in_place ? out : in, out, 0, static_cast<int>(in.l.size()),
          s.block);
  return out;
}

// The same signal on both channels; returns the left output.
static std::vector<float> run_mono(const dsp::CompressorParams &p,
                                   const std::vector<float> &x,
                                   const Setup &s = {}) {
  return run(p, {x, x}, s).l;
}

static double db(double x) { return 20.0 * std::log10(std::fabs(x)); }
static float level(double decibels) {
  return static_cast<float>(std::pow(10.0, decibels / 20.0));
}

static std::vector<float> constant(int n, double decibels) {
  return std::vector<float>(n, level(decibels));
}

static std::vector<float> sine(int n, double hz) {
  std::vector<float> x(n);
  for (int i = 0; i < n; ++i) {
    x[i] =
        static_cast<float>(std::sin(2.0 * std::numbers::pi * hz * i / 48000.0));
  }
  return x;
}

// Uniform noise between -0.5 and 0.5; the right channel differs in level.
static Stereo noise(int n) {
  Stereo x{std::vector<float>(n), std::vector<float>(n)};
  unsigned s = 1;
  for (int i = 0; i < n; ++i) {
    s = s * 1664525u + 1013904223u;
    x.l[i] = static_cast<float>(s >> 8) / (1 << 24) - 0.5f;
    x.r[i] = -0.3f * x.l[i];
  }
  return x;
}

static bool is_delayed(const std::vector<float> &out,
                       const std::vector<float> &in, int delay) {
  for (int i = 0; i < static_cast<int>(out.size()); ++i) {
    if (out[i] != (i < delay ? 0.0f : in[i - delay])) {
      return false;
    }
  }
  return true;
}

static bool all_finite(const std::vector<float> &x) {
  return std::all_of(x.begin(), x.end(),
                     [](float v) { return std::isfinite(v); });
}

// Harmonics 2 to 20 in percent, measured over the last second.
static double thd(const std::vector<float> &y, int hz) {
  double fundamental = 0.0, harmonics = 0.0;
  for (int k = 1; k <= 20 && k * hz < 24000; ++k) {
    double c = 0.0, s = 0.0;
    const size_t begin = y.size() - 48000;
    for (int i = 0; i < 48000; ++i) {
      const double phase = 2.0 * std::numbers::pi * k * hz * i / 48000.0;
      c += y[begin + i] * std::cos(phase);
      s += y[begin + i] * std::sin(phase);
    }
    (k == 1 ? fundamental : harmonics) += c * c + s * s;
  }
  return 100.0 * std::sqrt(harmonics / fundamental);
}

// ---- Steady state -----------------------------------------------------------

static void test_static_curve() {
  for (const auto &[in, want] : {std::pair{-30.0, -30.0},
                                 {-20.0, -20.0},
                                 {-10.0, -17.5},
                                 {0.0, -15.0}}) {
    near("static curve at " + std::to_string(static_cast<int>(in)) + " dB",
         db(run_mono({}, constant(48000, in)).back()), want, 0.01);
  }
}

static void test_exact_delay() {
  const Stereo x = noise(48000);
  Stereo quiet = x; // peak: -26 dB, below the threshold of -20 dB
  for (auto *ch : {&quiet.l, &quiet.r}) {
    for (float &v : *ch) {
      v *= 0.1f;
    }
  }
  const auto exact = [](const Stereo &out, const Stereo &in) {
    return is_delayed(out.l, in.l, 240) && is_delayed(out.r, in.r, 240);
  };
  check("below the threshold: output is the delayed input",
        exact(run({}, quiet), quiet));
  check("ratio 1: output is the delayed input", exact(run({.ratio = 1}, x), x));
  check("bypass: output is the delayed input",
        exact(run({.bypass = true}, x), x));
}

static void test_stereo_link() {
  const Stereo in{constant(48000, 0.0), constant(48000, -40.0)};
  for (const auto &[link, want] :
       {std::pair{0.0, -40.0}, {0.5, -47.5}, {1.0, -55.0}}) {
    const Stereo out = run({.link = link}, in);
    const std::string name =
        "link " + std::to_string(static_cast<int>(link * 100)) + "%: ";
    near(name + "loud channel", db(out.l.back()), -15.0, 0.01);
    near(name + "quiet channel", db(out.r.back()), want, 0.01);
  }

  // The link changes while the two channels have different reductions.
  dsp::Compressor c;
  c.set_params({.link = 0.0});
  c.prepare(48000.0);
  Stereo out = in;
  process(c, in, out, 0, 24000, 512);
  c.set_params({.link = 1.0});
  process(c, in, out, 24000, 48000, 512);
  near("link change from 0 to 100%: same gain on both channels",
       db(out.l.back()) - db(out.r.back()), 40.0, 0.01);
  near("reduction_db() is the reduction at the output", c.reduction_db(1), 15.0,
       0.01);
}

static void test_distortion() {
  for (const auto &[hz, limit] :
       {std::pair{50, 0.08}, {100, 0.001}, {1000, 0.001}}) {
    const double got =
        thd(run_mono({.release_ms = 100.0}, sine(4 * 48000, hz)), hz);
    std::printf("      THD at %d Hz: %.5f%%, limit %.3f%%\n", hz, got, limit);
    check("THD at " + std::to_string(hz) + " Hz", got <= limit);
  }
}

// ---- Gain loop --------------------------------------------------------------

// With these settings the core must do the same as AfSimpleAgc, including its
// lower limit on the gain ratio.
static void test_matches_agc() {
  const double max_gain = 1.5, reference = 0.24, rate = 1e-3;
  dsp::CompressorParams p;
  p.threshold_db = -db(max_gain);
  p.ratio = kInfinity;
  p.attack_ms = p.release_ms = 1000.0 / (2.0 * rate * 48000.0);
  p.makeup_db = db(max_gain * reference);

  Stereo x = noise(96000);
  for (int i = 0; i < 96000; ++i) {
    x.l[i] *= i < 48000 ? 3.0f : 100.0f; // the jump activates the limit
  }
  const std::vector<float> out = run_mono(p, x.l, kLoopOnly);

  double gain = max_gain, worst = 0.0;
  int limited = 0;
  for (int i = 0; i < 96000; ++i) {
    const double y = x.l[i] * gain;
    worst = std::max(worst, std::fabs(y * reference - out[i]));
    double z = 1.0 + rate * (1.0 - y * y);
    if (z < 0.5) {
      z = 0.5;
      ++limited;
    }
    gain = std::min(gain * z, max_gain);
  }
  std::printf("      largest difference from the AGC: %.2e, limit active on %d "
              "samples\n",
              worst, limited);
  check("the AGC comparison activates the limit", limited > 0);
  check("infinite ratio gives the same output as the AGC", worst < 1e-6);
}

// A step to 20 dB over the threshold, against the closed form of the loop.
static void test_attack() {
  const std::vector<float> out =
      run_mono({.ratio = kInfinity}, constant(4800, 0.0), kLoopOnly);
  double worst = 0.0;
  for (int i = 48; i <= 2400; ++i) { // 1 to 50 ms
    const double t = i / 480.0;      // in units of the 10 ms attack time
    const double w = 1.0 / (1.0 - (1.0 - 1.0 / 100.0) * std::exp(-t));
    const double over = db(out[i]) + 20.0;
    worst = std::max(worst, std::fabs(over - 10.0 * std::log10(w)));
  }
  near("attack: largest error against the formula, dB", worst, 0.0, 0.2);
}

static void test_release() {
  std::vector<float> x = constant(48000, 0.0);
  std::fill(x.begin() + 24000, x.end(), level(-120.0));
  const std::vector<float> out =
      run_mono({.ratio = kInfinity, .release_ms = 100.0}, x, kLoopOnly);
  near("release: rise at 100 ms, dB/s",
       (db(out[24000 + 4800]) - db(out[24000])) / 0.1, 43.43, 0.43);
}

// Without a high enough limit on the gain ratio, short attacks undershoot.
static void test_undershoot() {
  double worst = 0.0;
  for (double rate : {8000.0, 22050.0, 44100.0, 48000.0, 96000.0, 192000.0}) {
    for (double attack : {0.1, 0.2, 0.3, 0.5, 1.0, 2.0, 10.0}) {
      for (double over = 1.0; over <= 80.0; over += 0.5) {
        Setup s = kLoopOnly;
        s.sample_rate = rate;
        const std::vector<float> out =
            run_mono({.ratio = kInfinity, .attack_ms = attack},
                     constant(1000, -20.0 + over), s);
        worst = std::max(worst,
                         -20.0 - db(*std::min_element(out.begin(), out.end())));
      }
    }
  }
  near("undershoot after steps of 1 to 80 dB, dB", worst, 0.0, 0.01);
}

static void test_large_steps() {
  for (const auto &[from, to, want] :
       {std::tuple{-400.0, 0.0, -15.0}, {-20.0, 80.0, 5.0}}) {
    std::vector<float> x = constant(96000, from); // -400 dB is 0 in float
    std::fill(x.begin() + 24000, x.end(), level(to));
    const std::vector<float> out = run_mono({}, x);
    bool valid = true;
    for (int i = 240; i < 96000; ++i) { // gain above 0 and at most 1
      const float in = x[i - 240];
      valid = valid &&
              (in == 0.0f ? out[i] == 0.0f : out[i] > 0.0f && out[i] <= in);
    }
    const std::string name = "step from " +
                             std::to_string(static_cast<int>(from)) + " to " +
                             std::to_string(static_cast<int>(to)) + " dB: ";
    check(name + "gain stays above 0 and at most 1", valid);
    near(name + "settled level", db(out.back()), want, 0.01);
  }
}

// ---- Lookahead and peak hold ------------------------------------------------

static void test_first_sample() {
  std::vector<float> step = constant(20000, -40.0);
  std::fill(step.begin() + 10000, step.end(), 1.0f);
  std::vector<float> spike(20000, 0.0f);
  spike[10000] = 1.0f;
  for (const auto &[attack, want] : {std::pair{0.5, 15.00},
                                     {1.0, 14.98},
                                     {2.0, 14.74},
                                     {5.0, 13.55},
                                     {10.0, 12.04}}) {
    char name[64];
    std::snprintf(name, sizeof(name), "attack %.1f ms: reduction of ", attack);
    const dsp::CompressorParams p{.attack_ms = attack};
    near(std::string(name) + "a step", -db(run_mono(p, step)[10240]), want,
         0.05);
    near(std::string(name) + "a single sample", -db(run_mono(p, spike)[10240]),
         want, 0.05);
  }
}

// How much of the jump is reduced depends on the lookahead, not on the peak
// hold, which is at least 5 ms long.
static void test_selected_lookahead() {
  std::vector<float> step = constant(20000, -40.0);
  std::fill(step.begin() + 10000, step.end(), 1.0f);
  for (const auto &[ms, want] : {std::pair{0.0, 0.00},
                                 {1.0, 7.74},
                                 {2.0, 9.65},
                                 {5.0, 12.04},
                                 {10.0, 13.54}}) {
    const std::string name =
        "lookahead " + std::to_string(static_cast<int>(ms)) + " ms: ";
    const Setup s{.lookahead_ms = ms};
    const int delay = dsp::Compressor::lookahead_samples(48000.0, ms);
    near(name + "reduction of a step",
         -db(run_mono({}, step, s)[10000 + delay]), want, 0.05);
    near(name + "distortion at 50 Hz in %",
         thd(run_mono({}, sine(96000, 50), s), 50), 0.0, 0.05);
    near(name + "distortion at 100 Hz in %",
         thd(run_mono({}, sine(96000, 100), s), 100), 0.0, 0.001);
    const Stereo x = noise(20000);
    const Stereo out = run({.threshold_db = -60.0, .bypass = true}, x, s);
    check(name + "bypass only delays",
          is_delayed(out.l, x.l, delay) && is_delayed(out.r, x.r, delay));
  }
}

static void test_latency() {
  struct Row {
    double rate;
    int samples[dsp::kLookaheadChoiceCount];
  };
  for (const Row &row : {Row{44100.0, {0, 44, 88, 221, 441}},
                         Row{48000.0, {0, 48, 96, 240, 480}},
                         Row{96000.0, {0, 96, 192, 480, 960}},
                         Row{192000.0, {0, 192, 384, 960, 1920}}}) {
    for (int choice = 0; choice < dsp::kLookaheadChoiceCount; ++choice) {
      const double ms = dsp::kLookaheadChoicesMs[choice];
      const int want = row.samples[choice];
      dsp::Compressor c;
      c.prepare(row.rate, ms);
      std::vector<float> x(4000, 0.0f);
      x[1000] = 0.01f;
      const std::vector<float> out =
          run_mono({}, x, {.sample_rate = row.rate, .lookahead_ms = ms});
      check("latency at " + std::to_string(static_cast<int>(row.rate)) +
                " Hz, " + std::to_string(static_cast<int>(ms)) + " ms is " +
                std::to_string(want) + " samples",
            c.latency_samples() == want &&
                dsp::Compressor::lookahead_samples(row.rate, ms) == want &&
                out[1000 + want] == 0.01f);
    }
  }
  dsp::Compressor c;
  c.prepare(48000.0);
  check("latency without a selected lookahead is 5 ms",
        c.latency_samples() == 240);
}

// set_lookahead() must leave nothing of the sound or the gain from before.
static void test_lookahead_change() {
  const Stereo in = noise(48000);
  const dsp::CompressorParams p{.threshold_db = -40.0};
  for (double ms : dsp::kLookaheadChoicesMs) {
    const Stereo want = run(p, in, {.lookahead_ms = ms});
    for (double before : {0.0, 10.0}) {
      Stereo out = in;
      dsp::Compressor c;
      c.set_params(p);
      c.prepare(48000.0, before);
      process(c, in, out, 0, 24000, 512);
      c.set_lookahead(ms);
      process(c, in, out, 0, 48000, 512);
      check("lookahead changed from " +
                std::to_string(static_cast<int>(before)) + " to " +
                std::to_string(static_cast<int>(ms)) +
                " ms: same output as a new start",
            out.l == want.l && out.r == want.r);
    }
  }

  const double nan = std::numeric_limits<double>::quiet_NaN();
  for (const auto &[ms, want] : {std::pair{1000.0, 480},
                                 {1e300, 480},
                                 {kInfinity, 240},
                                 {nan, 240},
                                 {-1.0, 0}}) {
    Stereo out = in;
    dsp::Compressor c;
    c.prepare(48000.0);
    c.set_lookahead(ms);
    process(c, in, out, 0, 4800, 512);
    check("lookahead set to " + std::to_string(ms).substr(0, 7) +
              ": limited to " + std::to_string(want) + " samples",
          c.latency_samples() == want && all_finite(out.l));
  }
}

static void test_lookahead_parameter() {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  check("lookahead parameter: the default is 5 ms",
        dsp::lookahead_ms(dsp::kParamSpecs[dsp::kLookahead].def) == 5.0);
  bool ok = true;
  for (const auto &[value, want] : {std::pair{0.0, 0.0},
                                    {1.0, 1.0},
                                    {2.0, 2.0},
                                    {3.0, 5.0},
                                    {4.0, 10.0},
                                    {0.9, 0.0},
                                    {3.9, 5.0},
                                    {-1.0, 0.0},
                                    {99.0, 10.0},
                                    {nan, 5.0},
                                    {kInfinity, 5.0}}) {
    ok = ok && dsp::lookahead_ms(value) == want;
  }
  check("lookahead parameter: every value gives one of the choices", ok);
  check("lookahead parameter: fractions are discarded",
        dsp::clamp_param(dsp::kLookahead, 2.7) == 2.0);
}

// ---- Hold -------------------------------------------------------------------

static void test_hold() {
  const int n = 9600; // 200 ms
  // Lowest and highest level in the gap after a loud part, without the 5 ms
  // at its start that still contain delayed loud samples.
  const auto gap = [](const std::vector<float> &out, int begin) {
    const auto [low, high] =
        std::minmax_element(out.begin() + begin + 240, out.begin() + begin + n);
    return std::pair{db(*low), db(*high)};
  };

  std::vector<float> x = constant(6 * n, 0.0);
  for (int k = 1; k < 6; k += 2) {
    std::fill_n(x.begin() + k * n, n, level(-60.0));
  }
  const auto [low, high] = gap(run_mono({.hold_ms = 300.0}, x), 5 * n);
  near("hold 300 ms: lowest level in a 200 ms gap", low, -75.0, 0.05);
  near("hold 300 ms: highest level in a 200 ms gap", high, -75.0, 0.05);
  check("hold 0 ms: the gain rises in the same gap",
        gap(run_mono({.release_ms = 100.0}, x), 5 * n).second > -70.0);

  // A quieter steady part after a loud one: the gain rises to its settled
  // value, so no sample is above the target. The hold must still work in the
  // gap.
  std::vector<float> steady = constant(168000 + n, 0.0);
  std::fill(steady.begin() + 24000, steady.begin() + 168000, level(-6.0));
  std::fill_n(steady.begin() + 168000, n, level(-60.0));
  near("hold 300 ms: gap after the gain has risen to a steady value",
       gap(run_mono({.hold_ms = 300.0}, steady), 168000).second, -70.5, 0.05);

  // After the hold time the gain must return to 1.
  std::vector<float> ended = constant(4 * 48000, 0.0);
  std::fill(ended.begin() + 48000, ended.end(), level(-60.0));
  near("hold 300 ms: full recovery afterwards",
       db(run_mono({.hold_ms = 300.0}, ended).back()), -60.0, 0.01);
}

// ---- Robustness -------------------------------------------------------------

static void test_non_finite_input() {
  Stereo bad = noise(48000);
  Stereo zeroed = bad;
  const float inf = std::numeric_limits<float>::infinity();
  const float nan = std::numeric_limits<float>::quiet_NaN();
  for (const auto &[i, v] :
       {std::pair{1000, nan}, {5000, inf}, {5001, -inf}, {20000, nan}}) {
    bad.l[i] = v;
    zeroed.l[i] = 0.0f;
  }
  const Stereo out = run({}, bad), want = run({}, zeroed);
  check("NaN and infinity: output is finite",
        all_finite(out.l) && all_finite(out.r));
  check("NaN and infinity: processed like silent samples",
        out.l == want.l && out.r == want.r);

  std::vector<float> huge = constant(4800, -40.0);
  huge[1000] = std::numeric_limits<float>::max();
  check("largest float value: output is finite",
        all_finite(run_mono({}, huge)));
}

static void test_non_finite_parameters() {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  check("parameter values: NaN and infinity become the default",
        dsp::clamp_param(dsp::kRatio, nan) == 4.0 &&
            dsp::clamp_param(dsp::kRatio, kInfinity) == 4.0);
  check("parameter values: limited to the range",
        dsp::clamp_param(dsp::kRatio, 0.5) == 1.0 &&
            dsp::clamp_param(dsp::kRatio, 50.0) == 20.0);
  const dsp::CompressorParams p =
      dsp::make_params([](int id) { return dsp::kParamSpecs[id].max; });
  check("make_params() passes on every parameter",
        p.threshold_db == 0.0 && p.ratio == 20.0 && p.attack_ms == 200.0 &&
            p.release_ms == 2000.0 && p.link == 1.0 && p.makeup_db == 24.0 &&
            p.hold_ms == 1000.0);

  const Stereo in{constant(48000, 0.0), constant(48000, 0.0)};
  Stereo out = in;
  dsp::Compressor c;
  c.set_params({.threshold_db = nan});
  c.prepare(48000.0);
  process(c, in, out, 0, 1000, 512);
  c.set_params({});
  process(c, in, out, 1000, 48000, 512);
  near("gain loop recovers from a NaN threshold", db(out.l.back()), -15.0,
       0.01);
}

static void test_ratio_change() {
  const Stereo in{constant(48000, 0.0), constant(48000, 0.0)};
  Stereo out = in;
  dsp::Compressor c;
  c.set_params({.ratio = 1.0});
  c.prepare(48000.0);
  process(c, in, out, 0, 24000, 512);
  c.set_params({.ratio = 20.0});
  process(c, in, out, 24000, 48000, 512);
  double largest = 0.0;
  for (int i = 24000; i < 48000; ++i) {
    largest = std::max(largest, std::fabs(db(out.l[i]) - db(out.l[i - 1])));
  }
  check("ratio change from 1 to 20: no gain jump", largest <= 0.05);
  near("ratio change from 1 to 20: settled level", db(out.l.back()), -19.0,
       0.01);
}

static void test_block_sizes() {
  const Stereo in = noise(48000);
  const dsp::CompressorParams p{.link = 0.5, .hold_ms = 20.0};
  const Stereo want = run(p, in);
  for (int block : {1, 37, 64, 512}) {
    for (bool in_place : {false, true}) {
      const Stereo out = run(p, in, {.block = block, .in_place = in_place});
      check("block size " + std::to_string(block) +
                (in_place ? ", in place" : "") + ": same output",
            out.l == want.l && out.r == want.r);
    }
  }
}

static void test_empty_block() {
  const Stereo in = noise(4800);
  const dsp::CompressorParams p{.threshold_db = -40.0, .hold_ms = 20.0};
  Stereo out = in;
  dsp::Compressor c;
  c.set_params(p);
  c.prepare(48000.0);
  for (int i = 0; i < 4800; i += 100) {
    const float *ip[] = {&in.l[i], &in.r[i]};
    float *op[] = {&out.l[i], &out.r[i]};
    c.process(ip, op, 0);
    c.process(ip, op, 100);
  }
  const Stereo want = run(p, in);
  check("empty blocks between others: same output",
        out.l == want.l && out.r == want.r);
}

// reset() must leave nothing of the sound or the gain from before.
static void test_reset() {
  const Stereo in = noise(48000);
  const dsp::CompressorParams p{.threshold_db = -40.0, .hold_ms = 100.0};
  Stereo out = in;
  dsp::Compressor c;
  c.set_params(p);
  c.prepare(48000.0);
  process(c, in, out, 0, 24000, 512);
  c.reset();
  process(c, in, out, 0, 48000, 512);
  const Stereo want = run(p, in);
  check("reset(): same output as a new start",
        out.l == want.l && out.r == want.r);
  check("reset(): the latency stays", c.latency_samples() == 240);
}

static void test_bypass_change() {
  // On at 1 s, off at 2 s. Each fade ends within 0.25 s.
  const auto switched = [](dsp::CompressorParams p, const Stereo &in) {
    Stereo out = in;
    dsp::Compressor c;
    c.set_params(p);
    c.prepare(48000.0);
    process(c, in, out, 0, 48000, 512);
    p.bypass = true;
    c.set_params(p);
    process(c, in, out, 48000, 96000, 512);
    p.bypass = false;
    c.set_params(p);
    process(c, in, out, 96000, 144000, 512);
    return out;
  };
  const dsp::CompressorParams p{.threshold_db = -40.0};
  const Stereo in = noise(144000);
  const Stereo out = switched(p, in), want = run(p, in);
  const auto same = [](const std::vector<float> &a, const std::vector<float> &b,
                       int begin, int end, int delay) {
    return std::equal(a.begin() + begin, a.begin() + end,
                      b.begin() + begin - delay);
  };
  check("bypass switched on: exact input with the same delay",
        same(out.l, in.l, 60000, 96000, 240) &&
            same(out.r, in.r, 60000, 96000, 240));
  check("bypass switched off: same output as without bypass",
        same(out.l, want.l, 108000, 144000, 0) &&
            same(out.r, want.r, 108000, 144000, 0));

  const std::vector<float> steady = constant(144000, 0.0);
  const std::vector<float> y = switched({}, {steady, steady}).l;
  double largest = 0.0;
  for (int i = 24000; i < 144000; ++i) {
    largest = std::max(largest, std::fabs(db(y[i]) - db(y[i - 1])));
  }
  check("bypass switched on and off: no gain jump", largest <= 0.05);
}

int main() {
  test_static_curve();
  test_exact_delay();
  test_stereo_link();
  test_distortion();
  test_matches_agc();
  test_attack();
  test_release();
  test_undershoot();
  test_large_steps();
  test_first_sample();
  test_selected_lookahead();
  test_latency();
  test_lookahead_change();
  test_lookahead_parameter();
  test_hold();
  test_non_finite_input();
  test_non_finite_parameters();
  test_ratio_change();
  test_block_sizes();
  test_empty_block();
  test_reset();
  test_bypass_change();
  return report();
}
