// Tests the algorithm directly: no host and no plugin SDK.
#include <cstdio>
#include <vector>

#include "../src/core/compressor.h"

static int failures = 0;

static void check(const char *what, bool ok) {
  std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) {
    ++failures;
  }
}
static void near(const char *what, double got, double want, double tol) {
  std::printf("%s: %s (got %.3f, want %.3f)\n",
              std::fabs(got - want) <= tol ? "ok  " : "FAIL", what, got, want);
  if (std::fabs(got - want) > tol) {
    ++failures;
  }
}

struct Stereo {
  std::vector<float> l, r;
};

static Stereo run(const dsp::CompressorParams &p, const Stereo &in, int block,
                  bool in_place = false, double lookahead_ms = 5.0) {
  dsp::Compressor c;
  c.set_params(p);
  c.prepare(48000.0, lookahead_ms);
  Stereo out = in;
  const int n = static_cast<int>(in.l.size());
  for (int i = 0; i < n; i += block) {
    const Stereo &src = in_place ? out : in;
    const float *ip[] = {&src.l[i], &src.r[i]};
    float *op[] = {&out.l[i], &out.r[i]};
    c.process(ip, op, std::min(block, n - i));
  }
  return out;
}

static double db(double x) { return 20.0 * std::log10(std::fabs(x)); }

int main() {
  const int n = 48000;
  dsp::CompressorParams p; // threshold -20 dB, ratio 4, linked

  // Steady 0 dB on the left, -40 dB on the right.
  // Left is 20 dB over the threshold: reduction = 20 * (1 - 1/4) = 15 dB.
  const Stereo in{std::vector<float>(n, 1.0f), std::vector<float>(n, 0.01f)};

  Stereo out = run(p, in, 512);
  near("linked: left level", db(out.l.back()), -15.0, 0.01);
  near("linked: right gets the same reduction", db(out.r.back()), -55.0, 0.01);

  p.link = 0.0;
  out = run(p, in, 512);
  near("unlinked: left level", db(out.l.back()), -15.0, 0.01);
  near("unlinked: right is unchanged", db(out.r.back()), -40.0, 0.01);

  p.link = 0.5;
  out = run(p, in, 512);
  near("half linked: right gets half", db(out.r.back()), -47.5, 0.01);

  // After one attack time the reduction is 1 - 1/e of its final value.
  near("attack time", db(out.l[479]), -15.0 * (1.0 - std::exp(-1.0)), 0.01);

  const Stereo a = run(p, in, 512), b = run(p, in, 37),
               c = run(p, in, 64, true);
  check("block size does not change the output", a.l == b.l && a.r == b.r);
  check("in-place gives the same output", a.l == c.l && a.r == c.r);

  // ---- Lookahead ----
  using C = dsp::Compressor;
  check("5 ms is 240 samples at 48 kHz", C::lookahead_samples(48000.0) == 240);

  // At ratio 1 the output must be the input, exactly 240 samples late.
  Stereo noise = in;
  unsigned s = 1;
  for (int i = 0; i < n; ++i) {
    s = s * 1664525u + 1013904223u;
    noise.l[i] = static_cast<float>(s >> 8) / (1 << 24) - 0.5f;
    noise.r[i] = -0.3f * noise.l[i];
  }
  dsp::CompressorParams unity;
  unity.ratio = 1.0;
  dsp::CompressorParams bypassed;
  bypassed.bypass = true;
  const Stereo u = run(unity, noise, 512), y = run(bypassed, noise, 512);
  bool exact = true, exact_bypass = true;
  for (int i = 0; i < n; ++i) {
    const float want = i < 240 ? 0.0f : noise.l[i - 240];
    exact = exact && u.l[i] == want;
    exact_bypass = exact_bypass && y.l[i] == want;
  }
  check("delay is exactly 240 samples", exact);
  check("bypass keeps the same delay", exact_bypass);

  // -40 dB, then a jump to 0 dB at sample 10000. Full reduction is 15 dB.
  Stereo step{std::vector<float>(n, 0.01f), std::vector<float>(n, 0.01f)};
  for (int i = 10000; i < n; ++i) {
    step.l[i] = step.r[i] = 1.0f;
  }
  // A single full-scale sample.
  Stereo spike{std::vector<float>(n, 0.0f), std::vector<float>(n, 0.0f)};
  spike.l[10000] = spike.r[10000] = 1.0f;

  dsp::CompressorParams q;
  std::printf("\nReduction on the first sample of a 0 dB peak (full: 15 dB)\n");
  std::printf(
      "attack ms   no lookahead   5 ms lookahead   single sample, 5 ms\n");
  for (double attack : {0.5, 1.0, 2.0, 5.0, 10.0}) {
    q.attack_ms = attack;
    const double none = -db(run(q, step, 512, false, 0.0).l[10000]);
    const double ahead = -db(run(q, step, 512).l[10240]);
    const double one = -db(run(q, spike, 512).l[10240]);
    std::printf("%9.1f %14.2f %16.2f %21.2f\n", attack, none, ahead, one);
    const double want = 15.0 * (1.0 - std::exp(-241.0 / (attack * 48.0)));
    if (std::fabs(ahead - want) > 0.01 || std::fabs(one - want) > 0.01) {
      check("reduction matches the formula", false);
    }
  }
  return failures ? 1 : 0;
}
