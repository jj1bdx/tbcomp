// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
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
  void resize(int largest_window) { // allocates
    m_entries.assign(static_cast<size_t>(largest_window), Entry{});
    set_window(largest_window);
  }
  // Real-time safe. Forgets all values.
  void set_window(int window) {
    m_window = std::min(window, static_cast<int>(m_entries.size()));
    clear();
  }
  void clear() {
    m_head = m_count = 0;
    m_now = 0;
  }

  double push(double v) {
    const int size = static_cast<int>(m_entries.size());
    if (m_count > 0 && m_entries[m_head].time + m_window <= m_now) { // too old
      m_head = (m_head + 1) % size;
      --m_count;
    }
    // Smaller, older values can never be the maximum again.
    while (m_count > 0 && m_entries[(m_head + m_count - 1) % size].value <= v) {
      --m_count;
    }
    m_entries[(m_head + m_count) % size] = {v, m_now++};
    ++m_count;
    return m_entries[m_head].value;
  }

private:
  struct Entry {
    double value = 0.0;
    int64_t time = 0;
  };
  std::vector<Entry> m_entries;
  int m_window = 0; // at most the size of m_entries
  int m_head = 0, m_count = 0;
  int64_t m_now = 0;
};

class Compressor {
public:
  static constexpr int kChannels = 2;

  static constexpr double kLookaheadMs = 5.0; // default; 240 samples at 48 kHz
  static constexpr double kMaxLookaheadMs = 10.0;

  // The peak hold is at least this long, also with a shorter lookahead. A
  // shorter hold lets the gain move within each period of a low-frequency wave,
  // which causes distortion.
  static constexpr double kMinPeakHoldMs = 5.0;

  // Lowest gain ratio from one sample to the next (-6 dB). The loop uses a
  // first-order approximation of exp(), which becomes zero or negative for
  // large overshoots.
  static constexpr double kMinRatio = 0.5;

  // Highest attack rate d for which this limit does not let the gain fall too
  // far (1/6). The limit takes effect at y * y = 1 + (1 - kMinRatio) / d, and
  // kMinRatio * y must then be at least 1. The rate is higher only for attacks
  // near 0.1 ms at sample rates below 30 kHz.
  static constexpr double kMaxAttackRate =
      kMinRatio * kMinRatio / (1.0 + kMinRatio);

  static int lookahead_samples(double sample_rate, double ms = kLookaheadMs) {
    return static_cast<int>(std::lround(ms * 0.001 * sample_rate));
  }

  // Allocates memory: never call on the audio thread. Call before processing,
  // and when the sample rate changes. peak_window is the length of the peak
  // hold in samples; 0 means the lookahead or kMinPeakHoldMs, whichever is
  // longer.
  void prepare(double sample_rate, double lookahead_ms = kLookaheadMs,
               int peak_window = 0) {
    m_sample_rate = sample_rate;
    const int lookahead = lookahead_samples(sample_rate, lookahead_ms);
    // Room for every lookahead, so that set_lookahead() need not allocate.
    const int size =
        std::max(lookahead, lookahead_samples(sample_rate, kMaxLookaheadMs)) +
        1;
    for (int ch = 0; ch < kChannels; ++ch) {
      m_delay[ch].resize(static_cast<size_t>(size));
      m_peak_hold[ch].resize(std::max(size, peak_window));
    }
    update_coefficients();
    set_windows(lookahead, peak_window);
  }

  // Real-time safe. Changes the delay and clears the audio and the gain, so the
  // output is silent for the length of the new lookahead. Call after prepare(),
  // on the thread that calls process(). The value is limited to
  // kMaxLookaheadMs, or to the length given to prepare() if that is longer.
  void set_lookahead(double ms) {
    if (!std::isfinite(ms)) {
      ms = kLookaheadMs;
    }
    const double largest = static_cast<double>(m_delay[0].size() - 1);
    set_windows(static_cast<int>(std::lround(
                    std::clamp(ms * 0.001 * m_sample_rate, 0.0, largest))),
                0);
  }

  // How far the output is behind the input. Wrappers report this to the host.
  int latency_samples() const { return m_lookahead_samples; }

  // Real-time safe. Call on the audio thread between process() calls, or while
  // no audio is running.
  void reset() {
    for (int ch = 0; ch < kChannels; ++ch) {
      std::fill(m_delay[ch].begin(), m_delay[ch].end(), 0.0f);
      m_peak_hold[ch].clear();
    }
    m_write_index = 0;
    for (int ch = 0; ch < kChannels; ++ch) {
      m_loop_gain[ch] = 1.0;
      m_hold_count[ch] = 0;
      m_reduction_db[ch] = 0.0;
    }
    m_smoothed_slope = slope_target();
    m_smoothed_link = m_params.link;
    m_smoothed_makeup_db = m_params.makeup_db;
    m_smoothed_active = active_target();
  }

  // Real-time safe. Call on the audio thread between process() calls, or on
  // another thread while no audio is running, such as before prepare().
  void set_params(const CompressorParams &p) {
    m_params = p;
    update_coefficients();
  }

  // Real-time safe. in[ch] and out[ch] may be the same buffer.
  void process(const float *const *in, float *const *out, int frames) {
    const int size = m_lookahead_samples + 1;
    for (int i = 0; i < frames; ++i) {
      fade(m_smoothed_slope, slope_target());
      fade(m_smoothed_link, m_params.link);
      fade(m_smoothed_makeup_db, m_params.makeup_db);
      fade(m_smoothed_active, active_target());
      const int read_index = (m_write_index + 1) % size; // the oldest sample

      // 1. Gain loop: the reduction that brings each channel to the threshold.
      // As in the paper, the gain before the update applies to this sample.
      double full_db[kChannels];
      for (int ch = 0; ch < kChannels; ++ch) {
        // NaN and infinity would stay in the loop, so treat them as silence.
        const float x = std::isfinite(in[ch][i]) ? in[ch][i] : 0.0f;
        m_delay[ch][m_write_index] = x;
        full_db[ch] = -20.0 * std::log10(m_loop_gain[ch]);
        // Hold each peak until the delayed audio reaches it.
        update_gain(ch, m_peak_hold[ch].push(std::fabs(x)));
      }
      const double largest = std::max(full_db[0], full_db[1]);

      for (int ch = 0; ch < kChannels; ++ch) {
        // 2. Stereo link: move each channel towards the larger reduction.
        const double linked =
            full_db[ch] + m_smoothed_link * (largest - full_db[ch]);
        // 3. Ratio: apply only part of the reduction.
        m_reduction_db[ch] = m_smoothed_slope * linked;
        // 4. Apply the gain to the audio from m_lookahead_samples ago.
        const double gain = std::pow(
            10.0, m_smoothed_active *
                      (m_smoothed_makeup_db - m_reduction_db[ch]) / 20.0);
        out[ch][i] = static_cast<float>(m_delay[ch][read_index] * gain);
      }
      m_write_index = read_index;
    }
  }

  // Current gain reduction, for a meter. Read on the audio thread.
  double reduction_db(int ch) const { return m_reduction_db[ch]; }

private:
  void set_windows(int lookahead, int peak_window) {
    m_lookahead_samples = lookahead;
    if (peak_window <= 0) {
      peak_window = std::max(lookahead,
                             lookahead_samples(m_sample_rate, kMinPeakHoldMs)) +
                    1;
    }
    for (SlidingMax &peak_hold : m_peak_hold) {
      peak_hold.set_window(peak_window);
    }
    reset();
  }

  // One step of the AGC loop. m_loop_gain stays above 0 and at most 1, so that
  // levels below the threshold are not changed.
  void update_gain(int ch, double peak) {
    double &g = m_loop_gain[ch];
    const double y = g * peak * m_inverse_threshold;
    const double e = 1.0 - y * y; // negative: the level is above the threshold
    // Restart the hold at the target too (within 0.004 dB). A gain that has
    // risen to its settled value never takes the level above the target.
    if (m_hold_samples > 0 && e < 1e-3) {
      m_hold_count[ch] = m_hold_samples;
    }
    if (e < 0.0) {
      g *= std::max(1.0 + m_attack_rate * e, kMinRatio);
    } else if (m_hold_count[ch] > 0) {
      --m_hold_count[ch];
    } else {
      g = std::min(g * (1.0 + m_release_rate * e), 1.0);
    }
    // The input is finite, but a parameter might not be.
    if (!std::isfinite(g)) {
      g = 1.0;
    }
  }

  // Moves a value towards its target with a time constant of 10 ms, so that
  // parameter changes cause no clicks.
  void fade(double &value, double target) const {
    value += m_fade_coef * (target - value);
    if (std::fabs(target - value) < 1e-6) {
      value = target;
    }
  }
  double slope_target() const { return 1.0 - 1.0 / m_params.ratio; }
  double active_target() const { return m_params.bypass ? 0.0 : 1.0; }

  // The factor d of the paper: Ts / (2 * tau).
  double loop_rate(double ms) const {
    return 1.0 / (2.0 * ms * 0.001 * m_sample_rate);
  }
  void update_coefficients() {
    m_attack_rate = std::min(loop_rate(m_params.attack_ms), kMaxAttackRate);
    m_release_rate = loop_rate(m_params.release_ms);
    m_fade_coef = 1.0 - std::exp(-1.0 / (0.010 * m_sample_rate));
    m_inverse_threshold = std::pow(10.0, -m_params.threshold_db / 20.0);
    m_hold_samples =
        static_cast<int>(std::lround(m_params.hold_ms * 0.001 * m_sample_rate));
    for (int &count : m_hold_count) {
      count = std::min(count, m_hold_samples); // a shorter hold applies at once
    }
  }

  CompressorParams m_params;
  double m_sample_rate = 48000.0;
  double m_attack_rate = 0.0, m_release_rate = 0.0, m_fade_coef = 1.0;
  double m_inverse_threshold = 1.0;
  int m_hold_samples = 0;

  // Gain loop, one per channel.
  double m_loop_gain[kChannels] = {1.0, 1.0};
  int m_hold_count[kChannels] = {}; // samples left before the gain may rise
  double m_reduction_db[kChannels] = {};

  // Smoothed parameters.
  double m_smoothed_slope = 0.0;
  double m_smoothed_link = 1.0;
  double m_smoothed_makeup_db = 0.0;
  double m_smoothed_active = 1.0; // fades to 0 when bypassed

  int m_lookahead_samples = 0;
  int m_write_index = 0;
  std::vector<float> m_delay[kChannels] = {std::vector<float>(1),
                                           std::vector<float>(1)};
  SlidingMax m_peak_hold[kChannels];
};

} // namespace dsp
