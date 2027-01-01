// Stereo compressor with lookahead. The gain control is the automatic gain
// control (AGC) loop of E. Tisserand and Y. Berviller, "Design and
// implementation of a new digital automatic gain control", Electronics Letters,
// 52 (22), 2016, with a threshold, a ratio, and a limit on the gain change.
// Standard C++ only: no plugin, host or OS headers.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace dsp {

struct CompressorParams {
  double threshold_db = -20.0;
  double ratio = 4.0;
  // Time constants of the gain loop near its target. Far above the threshold
  // the gain falls faster; far below it, the loop gain rises by 4.34 / release
  // dB per second (release in seconds).
  double attack_ms = 10.0;
  double release_ms = 200.0;
  double link = 1.0; // 0: each channel has its own gain; 1: same gain for both
  double makeup_db = 0.0;
  double hold_ms = 0.0; // time before the gain may rise after a loud part
  bool bypass = false;  // unity gain; the delay stays, so timing never shifts
};

// Largest of the last `window` values, in constant average time per value.
class SlidingMax {
public:
  void resize(int window) { // allocates
    entries_.assign(static_cast<size_t>(window), Entry{});
    clear();
  }
  void clear() {
    head_ = count_ = 0;
    now_ = 0;
  }

  double push(double v) {
    const int size = static_cast<int>(entries_.size());
    if (count_ > 0 && entries_[head_].time + size <= now_) { // too old
      head_ = (head_ + 1) % size;
      --count_;
    }
    // Smaller, older values can never be the maximum again.
    while (count_ > 0 && entries_[(head_ + count_ - 1) % size].value <= v) {
      --count_;
    }
    entries_[(head_ + count_) % size] = {v, now_++};
    ++count_;
    return entries_[head_].value;
  }

private:
  struct Entry {
    double value = 0.0;
    int64_t time = 0;
  };
  std::vector<Entry> entries_;
  int head_ = 0, count_ = 0;
  int64_t now_ = 0;
};

class Compressor {
public:
  static constexpr int kChannels = 2;

  static constexpr double kLookaheadMs = 5.0; // 240 samples at 48 kHz

  // Lowest gain ratio from one sample to the next (-6 dB). The loop uses a
  // first-order approximation of exp(), which becomes zero or negative for
  // large overshoots. A limit below the square root of the attack rate lets the
  // gain fall too far; that rate is 0.11 for 0.1 ms at 44.1 kHz.
  static constexpr double kMinRatio = 0.5;

  static int lookahead_samples(double sample_rate, double ms = kLookaheadMs) {
    return static_cast<int>(std::lround(ms * 0.001 * sample_rate));
  }

  // Allocates memory: never call on the audio thread. Call before processing,
  // and when the sample rate changes. peak_window is the length of the peak
  // hold in samples; 0 means the lookahead window.
  void prepare(double sample_rate, double lookahead_ms = kLookaheadMs,
               int peak_window = 0) {
    sample_rate_ = sample_rate;
    lookahead_ = lookahead_samples(sample_rate, lookahead_ms);
    for (int ch = 0; ch < kChannels; ++ch) {
      delay_[ch].resize(static_cast<size_t>(lookahead_) + 1);
      hold_[ch].resize(peak_window > 0 ? peak_window : lookahead_ + 1);
    }
    update_coefficients();
    reset();
  }

  // How far the output is behind the input. Wrappers report this to the host.
  int latency_samples() const { return lookahead_; }

  // Real-time safe.
  void reset() {
    for (int ch = 0; ch < kChannels; ++ch) {
      std::fill(delay_[ch].begin(), delay_[ch].end(), 0.0f);
      hold_[ch].clear();
    }
    write_ = 0;
    for (int ch = 0; ch < kChannels; ++ch) {
      gain_[ch] = 1.0;
      hang_[ch] = 0;
      reduction_db_[ch] = 0.0;
    }
    slope_ = slope_target();
    link_ = params_.link;
    makeup_db_ = params_.makeup_db;
    active_ = active_target();
  }

  // Real-time safe. Call on the audio thread, between process() calls.
  void set_params(const CompressorParams &p) {
    params_ = p;
    update_coefficients();
  }

  // Real-time safe. in[ch] and out[ch] may be the same buffer.
  void process(const float *const *in, float *const *out, int frames) {
    const int size = lookahead_ + 1;
    for (int i = 0; i < frames; ++i) {
      fade(slope_, slope_target());
      fade(link_, params_.link);
      fade(makeup_db_, params_.makeup_db);
      fade(active_, active_target());
      const int read = (write_ + 1) % size; // the oldest sample

      // 1. Gain loop: the reduction that brings each channel to the threshold.
      // As in the paper, the gain before the update applies to this sample.
      double full_db[kChannels];
      for (int ch = 0; ch < kChannels; ++ch) {
        // NaN and infinity would stay in the loop, so treat them as silence.
        const float x = std::isfinite(in[ch][i]) ? in[ch][i] : 0.0f;
        delay_[ch][write_] = x;
        full_db[ch] = -20.0 * std::log10(gain_[ch]);
        // Hold each peak until the delayed audio reaches it.
        update_gain(ch, hold_[ch].push(std::fabs(x)));
      }
      const double largest = std::max(full_db[0], full_db[1]);

      for (int ch = 0; ch < kChannels; ++ch) {
        // 2. Stereo link: move each channel towards the larger reduction.
        const double linked = full_db[ch] + link_ * (largest - full_db[ch]);
        // 3. Ratio: apply only part of the reduction.
        reduction_db_[ch] = slope_ * linked;
        // 4. Apply the gain to the audio from lookahead_ samples ago.
        const double gain =
            std::pow(10.0, active_ * (makeup_db_ - reduction_db_[ch]) / 20.0);
        out[ch][i] = static_cast<float>(delay_[ch][read] * gain);
      }
      write_ = read;
    }
  }

  // Current gain reduction, for a meter. Read on the audio thread.
  double reduction_db(int ch) const { return reduction_db_[ch]; }

private:
  // One step of the AGC loop. gain_ stays above 0 and at most 1, so that levels
  // below the threshold are not changed.
  void update_gain(int ch, double peak) {
    double &g = gain_[ch];
    const double y = g * peak * inverse_threshold_;
    const double e = 1.0 - y * y; // negative: the level is above the threshold
    // Restart the hold at the target too (within 0.004 dB). A gain that has
    // risen to its settled value never takes the level above the target.
    if (hold_samples_ > 0 && e < 1e-3) {
      hang_[ch] = hold_samples_;
    }
    if (e < 0.0) {
      g *= std::max(1.0 + attack_rate_ * e, kMinRatio);
    } else if (hang_[ch] > 0) {
      --hang_[ch];
    } else {
      g = std::min(g * (1.0 + release_rate_ * e), 1.0);
    }
    // The input is finite, but a parameter might not be.
    if (!std::isfinite(g)) {
      g = 1.0;
    }
  }

  // Moves a value towards its target with a time constant of 10 ms, so that
  // parameter changes cause no clicks.
  void fade(double &value, double target) const {
    value += fade_coef_ * (target - value);
    if (std::fabs(target - value) < 1e-6) {
      value = target;
    }
  }
  double slope_target() const { return 1.0 - 1.0 / params_.ratio; }
  double active_target() const { return params_.bypass ? 0.0 : 1.0; }

  // The factor d of the paper: Ts / (2 * tau).
  double loop_rate(double ms) const {
    return 1.0 / (2.0 * ms * 0.001 * sample_rate_);
  }
  void update_coefficients() {
    attack_rate_ = loop_rate(params_.attack_ms);
    release_rate_ = loop_rate(params_.release_ms);
    fade_coef_ = 1.0 - std::exp(-1.0 / (0.010 * sample_rate_));
    inverse_threshold_ = std::pow(10.0, -params_.threshold_db / 20.0);
    hold_samples_ =
        static_cast<int>(std::lround(params_.hold_ms * 0.001 * sample_rate_));
    for (int &hang : hang_) {
      hang = std::min(hang, hold_samples_); // a shorter hold applies at once
    }
  }

  CompressorParams params_;
  double sample_rate_ = 48000.0;
  double attack_rate_ = 0.0, release_rate_ = 0.0, fade_coef_ = 1.0;
  double inverse_threshold_ = 1.0;
  int hold_samples_ = 0;

  // Gain loop, one per channel.
  double gain_[kChannels] = {1.0, 1.0};
  int hang_[kChannels] = {}; // samples left before the gain may rise
  double reduction_db_[kChannels] = {};

  // Smoothed parameters.
  double slope_ = 0.0;
  double link_ = 1.0;
  double makeup_db_ = 0.0;
  double active_ = 1.0; // fades to 0 when bypassed

  int lookahead_ = 0;
  int write_ = 0;
  std::vector<float> delay_[kChannels] = {std::vector<float>(1),
                                          std::vector<float>(1)};
  SlidingMax hold_[kChannels];
};

} // namespace dsp
