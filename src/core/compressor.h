// Stereo compressor with lookahead. Standard C++ only: no plugin, host or OS
// headers.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace dsp {

struct CompressorParams {
  double threshold_db = -20.0;
  double ratio = 4.0;
  double attack_ms = 10.0;
  double release_ms = 100.0;
  double link = 1.0; // 0: each channel has its own gain; 1: same gain for both
  double makeup_db = 0.0;
  bool bypass = false; // unity gain; the delay stays, so timing never shifts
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

  static int lookahead_samples(double sample_rate, double ms = kLookaheadMs) {
    return static_cast<int>(std::lround(ms * 0.001 * sample_rate));
  }

  // Allocates memory: never call on the audio thread. Call before processing,
  // and when the sample rate changes.
  void prepare(double sample_rate, double lookahead_ms = kLookaheadMs) {
    sample_rate_ = sample_rate;
    lookahead_ = lookahead_samples(sample_rate, lookahead_ms);
    for (int ch = 0; ch < kChannels; ++ch) {
      delay_[ch].resize(static_cast<size_t>(lookahead_) + 1);
      hold_[ch].resize(lookahead_ + 1);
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
    active_ = params_.bypass ? 0.0 : 1.0;
    for (double &r : reduction_db_) {
      r = 0.0;
    }
    makeup_db_ = params_.makeup_db;
  }

  // Real-time safe. Call on the audio thread, between process() calls.
  void set_params(const CompressorParams &p) {
    params_ = p;
    update_coefficients();
  }

  // Real-time safe. in[ch] and out[ch] may be the same buffer.
  void process(const float *const *in, float *const *out, int frames) {
    const int size = lookahead_ + 1;
    const double slope = 1.0 - 1.0 / params_.ratio;
    for (int i = 0; i < frames; ++i) {
      // 1. Gain computer: wanted reduction in dB for each channel.
      double want[kChannels];
      for (int ch = 0; ch < kChannels; ++ch) {
        const double level = std::max<double>(std::fabs(in[ch][i]), 1e-10);
        const double over = 20.0 * std::log10(level) - params_.threshold_db;
        want[ch] = std::max(over, 0.0) * slope;
      }
      const double loudest = std::max(want[0], want[1]);
      makeup_db_ += fade_coef_ * (params_.makeup_db - makeup_db_);
      const double active_target = params_.bypass ? 0.0 : 1.0;
      active_ += fade_coef_ * (active_target - active_);
      if (std::fabs(active_target - active_) < 1e-6) {
        active_ = active_target;
      }
      const int read = (write_ + 1) % size; // the oldest sample

      for (int ch = 0; ch < kChannels; ++ch) {
        // 2. Stereo link: move each channel towards the larger reduction.
        const double linked = want[ch] + params_.link * (loudest - want[ch]);
        // 3. Hold each peak until the delayed audio reaches it.
        const double target = hold_[ch].push(linked);
        // 4. Attack and release smoothing.
        double &r = reduction_db_[ch];
        r += (target > r ? attack_coef_ : release_coef_) * (target - r);
        if (r < 1e-9) {
          r = 0.0; // avoid denormals
        }
        // 5. Apply the gain to the audio from lookahead_ samples ago.
        delay_[ch][write_] = in[ch][i];
        const double gain = std::pow(10.0, active_ * (makeup_db_ - r) / 20.0);
        out[ch][i] = static_cast<float>(delay_[ch][read] * gain);
      }
      write_ = read;
    }
  }

  // Current gain reduction, for a meter. Read on the audio thread.
  double reduction_db(int ch) const { return reduction_db_[ch]; }

private:
  double coefficient(double ms) const {
    return 1.0 - std::exp(-1.0 / (ms * 0.001 * sample_rate_));
  }
  void update_coefficients() {
    attack_coef_ = coefficient(params_.attack_ms);
    release_coef_ = coefficient(params_.release_ms);
    fade_coef_ = coefficient(10.0);
  }

  CompressorParams params_;
  double sample_rate_ = 48000.0;
  double attack_coef_ = 1.0, release_coef_ = 1.0, fade_coef_ = 1.0;
  double makeup_db_ = 0.0;
  double active_ = 1.0; // fades to 0 when bypassed
  double reduction_db_[kChannels] = {};

  int lookahead_ = 0;
  int write_ = 0;
  std::vector<float> delay_[kChannels] = {std::vector<float>(1),
                                          std::vector<float>(1)};
  SlidingMax hold_[kChannels];
};

} // namespace dsp
