// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
// Loads the built AUv2 component, acts as its host, and tests what auval does
// not. Arguments: the component, and an AUv2 state from version 0.1.0.
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#import "au_host.h"
#include "check.h"

struct Choice {
  NSString *text;
  int samples; // at 48 kHz
};
static const Choice kChoices[] = {{@"0 ms", 0},
                                  {@"1 ms", 48},
                                  {@"2 ms", 96},
                                  {@"5 ms", 240},
                                  {@"10 ms", 480}};

static AudioComponent component = nullptr;

// Lets the main thread deliver the notifications that are waiting.
static void run_main_loop() {
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.03, false);
}

// ---- Plugin -----------------------------------------------------------------

class Plugin {
public:
  explicit Plugin(double sample_rate = 48000.0) {
    if (AudioComponentInstanceNew(component, &m_unit) != noErr) {
      std::puts("FAIL: cannot create the plugin");
      std::exit(1);
    }
    const AudioStreamBasicDescription format{
        .mSampleRate = sample_rate,
        .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = AudioFormatFlags{kAudioFormatFlagsNativeFloatPacked} |
                        AudioFormatFlags{kAudioFormatFlagIsNonInterleaved},
        .mBytesPerPacket = sizeof(float),
        .mFramesPerPacket = 1,
        .mBytesPerFrame = sizeof(float),
        .mChannelsPerFrame = 2,
        .mBitsPerChannel = 32};
    for (AudioUnitScope scope :
         {kAudioUnitScope_Input, kAudioUnitScope_Output}) {
      set_property(kAudioUnitProperty_StreamFormat, format, scope);
    }
    set_property(kAudioUnitProperty_SetRenderCallback,
                 AURenderCallbackStruct{read_input, this},
                 kAudioUnitScope_Input);
    AudioUnitAddPropertyListener(m_unit, kAudioUnitProperty_Latency,
                                 latency_changed, this);
  }
  ~Plugin() { dispose(); }
  Plugin(const Plugin &) = delete;

  void dispose() {
    if (m_unit != nullptr) {
      AudioComponentInstanceDispose(m_unit);
      m_unit = nullptr;
    }
  }
  void initialize() { AudioUnitInitialize(m_unit); }
  void uninitialize() { AudioUnitUninitialize(m_unit); }
  OSStatus reset() { return AudioUnitReset(m_unit, kAudioUnitScope_Global, 0); }

  template <class T>
  OSStatus set_property(AudioUnitPropertyID id, const T &value,
                        AudioUnitScope scope = kAudioUnitScope_Global) {
    return AudioUnitSetProperty(m_unit, id, scope, 0, &value, sizeof(value));
  }
  template <class T>
  OSStatus get_property(AudioUnitPropertyID id, T &value,
                        AudioUnitElement element = 0) const {
    UInt32 size = sizeof(value);
    return AudioUnitGetProperty(m_unit, id, kAudioUnitScope_Global, element,
                                &value, &size);
  }
  void set(AudioUnitParameterID id, float value) {
    AudioUnitSetParameter(m_unit, id, kAudioUnitScope_Global, 0, value, 0);
  }
  float get(AudioUnitParameterID id) const {
    float value = NAN;
    AudioUnitGetParameter(m_unit, id, kAudioUnitScope_Global, 0, &value);
    return value;
  }
  void set_bypass(bool bypass) {
    set_property(kAudioUnitProperty_BypassEffect, UInt32{bypass});
  }

  double latency() const {
    Float64 seconds = -1.0;
    get_property(kAudioUnitProperty_Latency, seconds);
    return seconds;
  }
  NSDictionary *save() const {
    CFPropertyListRef state = nullptr;
    get_property(kAudioUnitProperty_ClassInfo, state);
    return CFBridgingRelease(state);
  }
  OSStatus load(NSDictionary *state) {
    return set_property(kAudioUnitProperty_ClassInfo,
                        (__bridge CFPropertyListRef)state);
  }

  // Processes `in` on the calling thread and returns the left output. Both
  // input channels are the same.
  std::vector<float> render(const std::vector<float> &in, int block = 512) {
    std::vector<float> l(in.size()), r(in.size());
    m_input = &in;
    for (m_position = 0; m_position < in.size(); m_position += m_frames) {
      m_frames = std::min<size_t>(block, in.size() - m_position);
      const UInt32 bytes = static_cast<UInt32>(m_frames * sizeof(float));
      struct {
        AudioBufferList list;
        AudioBuffer second;
      } buffers;
      buffers.list.mNumberBuffers = 2;
      buffers.list.mBuffers[0] = {1, bytes, &l[m_position]};
      buffers.second = {1, bytes, &r[m_position]};
      AudioTimeStamp time{};
      time.mFlags = kAudioTimeStampSampleTimeValid;
      time.mSampleTime = m_sample_time;
      m_sample_time += static_cast<double>(m_frames);
      AudioUnitRenderActionFlags flags = 0;
      if (AudioUnitRender(m_unit, &flags, &time, 0,
                          static_cast<UInt32>(m_frames),
                          &buffers.list) != noErr) {
        check("AudioUnitRender()", false);
        break;
      }
    }
    return l;
  }
  // The same on another thread, like the audio thread of a host.
  std::vector<float> render_on_thread(const std::vector<float> &in) {
    std::vector<float> out;
    std::thread([&] { out = render(in); }).join();
    return out;
  }

  // The delay of a single sample, or -1 if it does not come out exactly once.
  int delay() {
    static constexpr int kPosition = 1000;
    std::vector<float> x(4000, 0.0f);
    render_on_thread(x);
    x[kPosition] = 0.01f;
    const std::vector<float> out = render_on_thread(x);
    const auto is_sound = [](float v) { return v != 0.0f; };
    if (std::count_if(out.begin(), out.end(), is_sound) != 1) {
      return -1;
    }
    return static_cast<int>(std::find_if(out.begin(), out.end(), is_sound) -
                            out.begin()) -
           kPosition;
  }

  // Notifications of a changed latency.
  int notified_count = 0;
  double notified_latency = -1.0; // read in the last one
  bool only_on_main_thread = true;

private:
  static OSStatus read_input(void *context, AudioUnitRenderActionFlags *,
                             const AudioTimeStamp *, UInt32, UInt32 frames,
                             AudioBufferList *data) {
    const Plugin &self = *static_cast<const Plugin *>(context);
    for (UInt32 ch = 0; ch < data->mNumberBuffers; ++ch) {
      std::copy_n(self.m_input->begin() +
                      static_cast<std::ptrdiff_t>(self.m_position),
                  frames, static_cast<float *>(data->mBuffers[ch].mData));
    }
    return noErr;
  }
  static void latency_changed(void *context, AudioUnit, AudioUnitPropertyID,
                              AudioUnitScope, AudioUnitElement) {
    Plugin &self = *static_cast<Plugin *>(context);
    ++self.notified_count;
    self.notified_latency = self.latency();
    self.only_on_main_thread =
        self.only_on_main_thread && pthread_main_np() != 0;
  }

  AudioUnit m_unit = nullptr;
  const std::vector<float> *m_input = nullptr;
  size_t m_position = 0, m_frames = 0;
  double m_sample_time = 0.0;
};

static int silent_count(const std::vector<float> &x) {
  return static_cast<int>(std::count(x.begin(), x.end(), 0.0f));
}

// Calls change() repeatedly for 0.5 seconds while another thread renders a
// constant signal. Returns false if a block contains an invalid value, or if
// `silence_allowed` is false and a block contains silence.
template <class Change>
static bool render_during(Plugin &plugin, bool silence_allowed, Change change) {
  const std::vector<float> x(64, 1.0f);
  for (int i = 0; i < 100; ++i) {
    plugin.render(x); // fill the delay line
  }
  std::atomic<bool> stop = false;
  std::atomic<bool> valid = true;
  std::atomic<int> block_count = 0;
  std::thread audio([&] {
    while (!stop) {
      const std::vector<float> out = plugin.render(x);
      valid = valid && std::all_of(out.begin(), out.end(), [&](float v) {
                return std::isfinite(v) && std::fabs(v) <= 1.01f &&
                       (silence_allowed || v != 0.0f);
              });
      ++block_count;
    }
  });
  const auto end =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  while (std::chrono::steady_clock::now() < end) {
    for (int i = 0; i < 8; ++i) {
      change();
    }
    std::this_thread::sleep_for(std::chrono::microseconds(1));
  }
  stop = true;
  audio.join();
  return valid && block_count > 100;
}

// ---- Lookahead parameter ----------------------------------------------------

static void test_lookahead_parameter() {
  const Plugin plugin;
  AudioUnitParameterInfo info{};
  plugin.get_property(kAudioUnitProperty_ParameterInfo, info, kLookahead);
  check("lookahead: a list from 0 to 4, with the default 3",
        info.unit == kAudioUnitParameterUnit_Indexed && info.minValue == 0.0f &&
            info.maxValue == 4.0f && info.defaultValue == 3.0f &&
            (info.flags & kAudioUnitParameterFlag_ValuesHaveStrings) != 0 &&
            (info.flags & kAudioUnitParameterFlag_NonRealTime) != 0);

  CFArrayRef list = nullptr;
  const OSStatus listed = plugin.get_property(
      kAudioUnitProperty_ParameterValueStrings, list, kLookahead);
  NSArray *texts = CFBridgingRelease(list);
  bool ok = listed == noErr && texts.count == std::size(kChoices);
  for (size_t i = 0; ok && i < std::size(kChoices); ++i) {
    ok = [texts[i] isEqual:kChoices[i].text];
  }
  check("lookahead: texts for the list", ok);
  CFArrayRef none = nullptr;
  check("threshold: no texts for a list",
        plugin.get_property(kAudioUnitProperty_ParameterValueStrings, none,
                            kThreshold) != noErr);

  ok = true;
  for (size_t i = 0; i < std::size(kChoices); ++i) {
    const float value = static_cast<float>(i);
    AudioUnitParameterStringFromValue from_value{
        .inParamID = kLookahead, .inValue = &value, .outString = nullptr};
    ok = ok && plugin.get_property(kAudioUnitProperty_ParameterStringFromValue,
                                   from_value) == noErr;
    NSString *text = CFBridgingRelease(from_value.outString);
    ok = ok && [text isEqual:kChoices[i].text];
    AudioUnitParameterValueFromString from_text{
        .inParamID = kLookahead,
        .inString = (__bridge CFStringRef)kChoices[i].text,
        .outValue = -1.0f};
    ok = ok &&
         plugin.get_property(kAudioUnitProperty_ParameterValueFromString,
                             from_text) == noErr &&
         from_text.outValue == value;
  }
  check("lookahead: text from a value, and value from a text", ok);
  AudioUnitParameterValueFromString unknown{
      .inParamID = kLookahead, .inString = CFSTR("3 ms"), .outValue = 0.0f};
  AudioUnitParameterValueFromString null{
      .inParamID = kLookahead, .inString = nullptr, .outValue = 0.0f};
  check("lookahead: error code for an unknown text",
        plugin.get_property(kAudioUnitProperty_ParameterValueFromString,
                            unknown) == kAudioUnitErr_InvalidPropertyValue);
  check("lookahead: error code for a null text",
        plugin.get_property(kAudioUnitProperty_ParameterValueFromString,
                            null) == kAudioUnitErr_InvalidPropertyValue);
}

// ---- Delay, latency, and notifications --------------------------------------

static void test_lookahead_change() {
  Plugin plugin;
  plugin.initialize();
  check("lookahead: 5 ms at the start",
        plugin.latency() == 0.005 && plugin.delay() == 240);
  run_main_loop();
  for (int choice : {0, 1, 2, 4, 3}) {
    plugin.notified_count = 0;
    plugin.set(kLookahead, static_cast<float>(choice));
    const int want = kChoices[choice].samples;
    const int delay = plugin.delay();
    run_main_loop();
    check("lookahead " + std::string(kChoices[choice].text.UTF8String) +
              " while initialized: delay, latency, and one notification",
          delay == want && plugin.notified_latency == want / 48000.0 &&
              plugin.notified_count == 1);
  }
  plugin.notified_count = 0;
  plugin.set(kThreshold, -30.0f);
  plugin.render_on_thread(std::vector<float>(2000, 0.1f));
  run_main_loop();
  check("another parameter: no notification", plugin.notified_count == 0);

  std::vector<float> sine(500);
  for (size_t i = 0; i < sine.size(); ++i) {
    sine[i] = std::sin(static_cast<float>(i) * 0.1f);
  }
  bool ok = true;
  for (int i = 0; i < 2000; ++i) {
    plugin.set(kLookahead, static_cast<float>(i % 5));
    const std::vector<float> out = plugin.render_on_thread(sine);
    ok = ok && std::all_of(out.begin(), out.end(), [](float v) {
           return std::isfinite(v) && std::fabs(v) <= 1.01f;
         });
  }
  run_main_loop();
  plugin.set(kLookahead, 2.0f);
  check("a new lookahead in each of 2000 blocks: valid output, correct delay",
        ok && plugin.delay() == 96 && plugin.latency() == 0.002);

  plugin.uninitialize();
  plugin.set(kLookahead, 1.0f);
  plugin.initialize();
  check("change while not initialized: applied by the next start",
        plugin.delay() == 48);
  run_main_loop();
  check("notifications only on the main thread", plugin.only_on_main_thread);

  plugin.set(kLookahead, 4.0f);
  plugin.render_on_thread(std::vector<float>(1000, 0.1f));
  plugin.notified_count = 0;
  plugin.dispose();
  run_main_loop();
  check("deleted while a notification is waiting: no notification",
        plugin.notified_count == 0);
}

static void test_many_instances() {
  for (int i = 0; i < 200; ++i) {
    Plugin plugin(96000.0);
    plugin.initialize();
    plugin.set(kLookahead, static_cast<float>(i % 5));
    plugin.render_on_thread(std::vector<float>(1000, 0.1f));
    if (i % 2 == 1) {
      std::thread([&] { plugin.dispose(); }).join();
    } else {
      plugin.dispose();
    }
    if (i % 3 == 0) {
      run_main_loop();
    }
  }
  check("200 instances created and deleted, also on another thread", true);
}

// ---- State ------------------------------------------------------------------

static void test_state(NSDictionary *old_state) {
  Plugin plugin;
  plugin.initialize();
  plugin.set(kThreshold, -30.0f);
  plugin.set(kLookahead, 4.0f);
  plugin.delay();
  run_main_loop();
  NSDictionary *saved = plugin.save();

  plugin.notified_count = 0;
  check("state from version 0.1.0: 5 ms, with a notification",
        plugin.load(old_state) == noErr && plugin.get(kLookahead) == 3.0f &&
            plugin.notified_count >= 1 && plugin.notified_latency == 0.005 &&
            plugin.delay() == 240);
  check("state from version 0.1.0: threshold",
        plugin.get(kThreshold) == -33.0f);
  check("state with 10 ms",
        plugin.load(saved) == noErr && plugin.get(kLookahead) == 4.0f &&
            plugin.get(kThreshold) == -30.0f &&
            plugin.notified_latency == 0.01 && plugin.delay() == 480);
  check("invalid state: rejected, and 10 ms stays", plugin.load(@{
    @"x" : @1
  }) != noErr && plugin.get(kLookahead) == 4.0f && plugin.delay() == 480);

  check("state loaded during rendering: no interruption",
        render_during(plugin, false, [&] { plugin.load(saved); }));
}

// ---- Bypass and reset -------------------------------------------------------

static void test_bypass() {
  Plugin plugin;
  plugin.initialize();
  std::vector<float> x(48000);
  for (size_t i = 0; i < x.size(); ++i) {
    x[i] = 0.75f + 0.25f * std::sin(static_cast<float>(i) * 0.1f); // never 0
  }
  plugin.render(x);
  plugin.set_bypass(true);
  std::vector<float> out = plugin.render(x);
  check("bypass: exact input with the same delay",
        silent_count(out) == 0 && std::equal(out.begin() + 24000, out.end(),
                                             x.begin() + 24000 - 240));
  plugin.set_bypass(false);
  out = plugin.render(x);
  near("bypass switched off: silent samples", silent_count(out), 0.0, 0.0);
  check("bypass switched off: the level is reduced again",
        *std::max_element(out.begin() + 24000, out.end()) < 0.2f);
  UInt8 too_short = 1;
  check("bypass: error code for a value that is too short",
        plugin.set_property(kAudioUnitProperty_BypassEffect, too_short) ==
            kAudioUnitErr_InvalidPropertyValue);
}

static void test_reset() {
  Plugin plugin;
  plugin.initialize();
  const std::vector<float> x(4800, 1.0f);
  plugin.render(x);
  check("AudioUnitReset() succeeds", plugin.reset() == noErr);
  const std::vector<float> out = plugin.render(x);
  check("AudioUnitReset() clears the delay",
        silent_count(out) == 240 &&
            std::all_of(out.begin(), out.begin() + 240,
                        [](float v) { return v == 0.0f; }));
}

// ---- Threads ----------------------------------------------------------------

// Errors between threads are found only with -DTBCOMP_SANITIZE=thread. The
// other builds only check the output.
static void test_threads() {
  Plugin plugin;
  plugin.initialize();
  check("AudioUnitReset() during rendering: valid output",
        render_during(plugin, true, [&] { plugin.reset(); }));
  bool bypass = false;
  check("bypass switched during rendering: valid output, no interruption",
        render_during(plugin, false, [&] {
          bypass = !bypass;
          plugin.set_bypass(bypass);
        }));
}

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc != 3) {
      std::puts("usage: test_au <component> <state from 0.1.0>");
      return 2;
    }
    component = register_component([NSBundle bundleWithPath:@(argv[1])]);
    NSDictionary *old_state =
        [NSDictionary dictionaryWithContentsOfFile:@(argv[2])];
    if (component == nullptr || old_state == nil) {
      std::puts("FAIL: cannot load the component or the state");
      return 1;
    }
    test_lookahead_parameter();
    test_lookahead_change();
    test_many_instances();
    test_state(old_state);
    test_bypass();
    test_reset();
    test_threads();
    return report();
  }
}
