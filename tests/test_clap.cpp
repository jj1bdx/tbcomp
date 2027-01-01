// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
// Loads the built CLAP plugin, acts as its host, and tests what clap-validator
// does not. Arguments: the binary inside the bundle, and the version number.
#include <clap/clap.h>
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "check.h"

// Written out instead of taken from the source, because saved projects contain
// these numbers.
enum : clap_id {
  kThreshold = 0,
  kRatio = 1,
  kMakeup = 5,
  kHold = 6,
  kLookahead = 7,
  kBypass = 1000,
  kVersion = 1001
};
static constexpr int kSharedParamCount = 8;

struct Choice {
  const char *text;
  int samples; // at 48 kHz
};
static constexpr Choice kChoices[] = {
    {"0 ms", 0}, {"1 ms", 48}, {"2 ms", 96}, {"5 ms", 240}, {"10 ms", 480}};

// ---- Host -------------------------------------------------------------------

static std::atomic<int> restart_count = 0;
static int latency_change_count = 0;
static int rescan_count = 0;

static const void *host_get_extension(const clap_host_t *, const char *id) {
  static const clap_host_latency_t latency{
      .changed = [](const clap_host_t *) { ++latency_change_count; }};
  static const clap_host_params_t params{
      .rescan =
          [](const clap_host_t *, clap_param_rescan_flags flags) {
            rescan_count += flags == CLAP_PARAM_RESCAN_VALUES;
          },
      .clear = [](const clap_host_t *, clap_id, clap_param_clear_flags) {},
      .request_flush = [](const clap_host_t *) {}};
  if (std::strcmp(id, CLAP_EXT_LATENCY) == 0) {
    return &latency;
  }
  return std::strcmp(id, CLAP_EXT_PARAMS) == 0 ? &params : nullptr;
}

static const clap_host_t kHost{
    .clap_version = CLAP_VERSION_INIT,
    .host_data = nullptr,
    .name = "test",
    .vendor = "test",
    .url = "",
    .version = "1",
    .get_extension = host_get_extension,
    .request_restart = [](const clap_host_t *) { ++restart_count; },
    .request_process = [](const clap_host_t *) {},
    .request_callback = [](const clap_host_t *) {}};

struct Event {
  uint32_t time;
  clap_id id;
  double value;
};

// A list of parameter events, as the plugin reads it.
class EventList {
public:
  explicit EventList(const std::vector<Event> &events) {
    for (const Event &event : events) {
      clap_event_param_value_t e{};
      e.header = {.size = sizeof(e),
                  .time = event.time,
                  .space_id = CLAP_CORE_EVENT_SPACE_ID,
                  .type = CLAP_EVENT_PARAM_VALUE,
                  .flags = 0};
      e.param_id = event.id;
      e.note_id = -1;
      e.port_index = e.channel = e.key = -1;
      e.value = event.value;
      m_events.push_back(e);
    }
  }
  EventList(const EventList &) = delete;
  const clap_input_events_t *get() const { return &m_list; }

private:
  static const EventList &self(const clap_input_events_t *list) {
    return *static_cast<const EventList *>(list->ctx);
  }
  std::vector<clap_event_param_value_t> m_events;
  clap_input_events_t m_list{
      .ctx = this,
      .size =
          [](const clap_input_events_t *list) {
            return static_cast<uint32_t>(self(list).m_events.size());
          },
      .get = [](const clap_input_events_t *list,
                uint32_t i) { return &self(list).m_events[i].header; }};
};

// ---- Saved state ------------------------------------------------------------

using Bytes = std::vector<char>;

struct StateEntry {
  uint32_t id;
  uint32_t reserved;
  double value;
};
static constexpr size_t kHeaderSize = 12; // identifier, version, entry count
static constexpr size_t kVersionOffset = 4, kCountOffset = 8;

static std::vector<StateEntry> entries_of(const Bytes &state) {
  std::vector<StateEntry> entries((state.size() - kHeaderSize) /
                                  sizeof(StateEntry));
  std::memcpy(entries.data(), state.data() + kHeaderSize,
              entries.size() * sizeof(StateEntry));
  return entries;
}

static Bytes with_entries(Bytes state, const std::vector<StateEntry> &entries) {
  const uint32_t count = static_cast<uint32_t>(entries.size());
  std::memcpy(state.data() + kCountOffset, &count, sizeof(count));
  state.resize(kHeaderSize + count * sizeof(StateEntry));
  std::memcpy(state.data() + kHeaderSize, entries.data(),
              count * sizeof(StateEntry));
  return state;
}

static Bytes with_value(const Bytes &state, clap_id id, double value) {
  std::vector<StateEntry> entries = entries_of(state);
  for (StateEntry &entry : entries) {
    if (entry.id == id) {
      entry.value = value;
    }
  }
  return with_entries(state, entries);
}

// ---- Plugin -----------------------------------------------------------------

static const clap_plugin_factory_t *factory = nullptr;

struct Stereo {
  explicit Stereo(std::vector<float> x) : l(x), r(std::move(x)) {}
  explicit Stereo(int n) : l(n), r(n) {}
  std::vector<float> l, r;
};

class Plugin {
public:
  Plugin() {
    m_plugin = factory->create_plugin(factory, &kHost, "tokyo.jj1bdx.tbcomp");
    if (m_plugin == nullptr || !m_plugin->init(m_plugin)) {
      std::puts("FAIL: cannot create the plugin");
      std::exit(1);
    }
    params = extension<clap_plugin_params_t>(CLAP_EXT_PARAMS);
    m_state = extension<clap_plugin_state_t>(CLAP_EXT_STATE);
    m_latency = extension<clap_plugin_latency_t>(CLAP_EXT_LATENCY);
  }
  ~Plugin() {
    deactivate();
    m_plugin->destroy(m_plugin);
  }
  Plugin(const Plugin &) = delete;

  void activate(double sample_rate = 48000.0) {
    m_plugin->activate(m_plugin, sample_rate, 1, kMaxFrames);
    m_plugin->start_processing(m_plugin);
    m_active = true;
  }
  void deactivate() {
    if (m_active) {
      m_plugin->stop_processing(m_plugin);
      m_plugin->deactivate(m_plugin);
      m_active = false;
    }
  }
  void restart(double sample_rate = 48000.0) {
    deactivate();
    activate(sample_rate);
  }

  void process(const Stereo &in, Stereo &out, int begin, int frames,
               const std::vector<Event> &events = {}) {
    float *ip[] = {const_cast<float *>(in.l.data()) + begin,
                   const_cast<float *>(in.r.data()) + begin};
    float *op[] = {out.l.data() + begin, out.r.data() + begin};
    clap_audio_buffer_t ib{}, ob{};
    ib.data32 = ip;
    ob.data32 = op;
    ib.channel_count = ob.channel_count = 2;
    const EventList list(events);
    const clap_output_events_t no_output{
        .ctx = nullptr,
        .try_push = [](const clap_output_events_t *,
                       const clap_event_header_t *) { return true; }};
    clap_process_t p{};
    p.frames_count = static_cast<uint32_t>(frames);
    p.audio_inputs = &ib;
    p.audio_outputs = &ob;
    p.audio_inputs_count = p.audio_outputs_count = 1;
    p.in_events = list.get();
    p.out_events = &no_output;
    m_plugin->process(m_plugin, &p);
  }

  // Changes parameters with an empty block.
  void set(const std::vector<Event> &events) {
    Stereo none(1);
    process(none, none, 0, 0, events);
  }
  double get(clap_id id) const {
    double value = std::numeric_limits<double>::quiet_NaN();
    params->get_value(m_plugin, id, &value);
    return value;
  }

  // The streams transfer only a few bytes at a time, as a host may do.
  Bytes save() const {
    Bytes bytes;
    const clap_ostream_t stream{
        .ctx = &bytes,
        .write = [](const clap_ostream_t *s, const void *data,
                    uint64_t size) -> int64_t {
          const auto *begin = static_cast<const char *>(data);
          const int64_t n = static_cast<int64_t>(std::min<uint64_t>(size, 5));
          auto &to = *static_cast<Bytes *>(s->ctx);
          to.insert(to.end(), begin, begin + n);
          return n;
        }};
    return m_state->save(m_plugin, &stream) ? bytes : Bytes{};
  }
  bool load(const Bytes &bytes) {
    struct Reader {
      const Bytes &bytes;
      size_t position;
    } reader{bytes, 0};
    const clap_istream_t stream{
        .ctx = &reader,
        .read = [](const clap_istream_t *s, void *data,
                   uint64_t size) -> int64_t {
          Reader &from = *static_cast<Reader *>(s->ctx);
          const size_t n =
              std::min<size_t>({static_cast<size_t>(size), 3,
                                from.bytes.size() - from.position});
          std::memcpy(data, from.bytes.data() + from.position, n);
          from.position += n;
          return static_cast<int64_t>(n);
        }};
    return m_state->load(m_plugin, &stream);
  }

  int latency() const { return static_cast<int>(m_latency->get(m_plugin)); }

  // The delay of a single sample, or -1 if it does not come out exactly once.
  int delay() {
    static constexpr int kPosition = 1000;
    const Stereo silence(kMaxFrames);
    Stereo spike(kMaxFrames), out(kMaxFrames);
    spike.l[kPosition] = spike.r[kPosition] = 0.01f;
    process(silence, out, 0, kMaxFrames);
    process(spike, out, 0, kMaxFrames);
    const auto is_sound = [](float v) { return v != 0.0f; };
    if (std::count_if(out.l.begin(), out.l.end(), is_sound) != 1) {
      return -1;
    }
    return static_cast<int>(std::find_if(out.l.begin(), out.l.end(), is_sound) -
                            out.l.begin()) -
           kPosition;
  }

  const clap_plugin_t *get() const { return m_plugin; }
  const clap_plugin_params_t *params = nullptr;

private:
  static constexpr int kMaxFrames = 4096;
  template <class T> const T *extension(const char *id) const {
    return static_cast<const T *>(m_plugin->get_extension(m_plugin, id));
  }
  const clap_plugin_t *m_plugin = nullptr;
  const clap_plugin_state_t *m_state = nullptr;
  const clap_plugin_latency_t *m_latency = nullptr;
  bool m_active = false;
};

// ---- Parameters and audio ---------------------------------------------------

static void test_parameter_list() {
  const Plugin plugin;
  const clap_plugin_t *p = plugin.get();
  const uint32_t count = plugin.params->count(p);
  int bypass_count = 0;
  for (uint32_t i = 0; i < count; ++i) {
    clap_param_info_t info{};
    plugin.params->get_info(p, i, &info);
    bypass_count += info.id == kBypass &&
                    (info.flags & CLAP_PARAM_IS_BYPASS) != 0 &&
                    (info.flags & CLAP_PARAM_IS_STEPPED) != 0;
  }
  check("10 parameters, one of them bypass", count == 10 && bypass_count == 1);
  double value = 0.0;
  clap_param_info_t info{};
  check("unknown parameter IDs and indices are rejected",
        !plugin.params->get_value(p, kSharedParamCount, &value) &&
            !plugin.params->get_value(p, kVersion + 1, &value) &&
            !plugin.params->get_info(p, count, &info));
}

static void test_processing() {
  Plugin plugin;
  plugin.activate();
  std::vector<float> sine(48000);
  for (size_t i = 0; i < sine.size(); ++i) {
    sine[i] = std::sin(static_cast<float>(i) * 0.1f);
  }
  const Stereo in(sine);
  Stereo out(48000);
  for (int i = 0; i < 48000; i += 1000) {
    plugin.process(in, out, i, 1000,
                   i == 24000 ? std::vector<Event>{{0, kBypass, 1.0}}
                              : std::vector<Event>{});
  }
  const float peak =
      *std::max_element(out.l.begin() + 20000, out.l.begin() + 24000);
  near("output level for a sine at 0 dB, in dB", 20.0 * std::log10(peak), -15.0,
       0.05);
  check("bypass event: exact input with the same delay",
        plugin.get(kBypass) == 1.0 &&
            std::equal(out.l.begin() + 40000, out.l.end(),
                       in.l.begin() + 40000 - 240));
  plugin.set({{0, kThreshold, -33.0}, {0, kBypass, 0.0}});
  check("events in an empty block are applied",
        plugin.get(kThreshold) == -33.0 && plugin.get(kBypass) == 0.0);
}

static void test_version_parameter(const char *version) {
  Plugin plugin;
  plugin.activate();
  const clap_plugin_t *p = plugin.get();
  clap_param_info_t info{};
  check("version number: ID, name, group, flags, and range",
        plugin.params->get_info(p, 9, &info) && info.id == kVersion &&
            std::string(info.name) == "Version number" &&
            std::string(info.module) == "About" &&
            info.flags == (CLAP_PARAM_IS_READONLY | CLAP_PARAM_IS_STEPPED |
                           CLAP_PARAM_IS_ENUM) &&
            info.min_value == 0.0 && info.max_value == 0.0 &&
            info.default_value == 0.0);
  char text[32] = "";
  double value = -1.0;
  check("version number: the text is the version of the build",
        plugin.params->value_to_text(p, kVersion, 0.0, text, sizeof(text)) &&
            std::string(text) == version &&
            std::string(p->desc->version) == version);
  check("version number: only this text is accepted",
        plugin.params->text_to_value(p, kVersion, version, &value) &&
            value == 0.0 &&
            !plugin.params->text_to_value(p, kVersion, "9.9.9", &value));
  const Bytes before = plugin.save();
  plugin.set({{0, kVersion, 5.0}});
  const std::vector<StateEntry> entries = entries_of(before);
  check("version number: cannot be changed, and is not saved",
        plugin.get(kVersion) == 0.0 && plugin.save() == before &&
            std::none_of(entries.begin(), entries.end(),
                         [](const StateEntry &e) { return e.id == kVersion; }));
}

// ---- State ------------------------------------------------------------------

static void test_state() {
  Plugin plugin;
  plugin.activate();
  Stereo audio(100);
  plugin.process(audio, audio, 0, 100,
                 {{0, kThreshold, -33.0},
                  {0, kRatio, 7.0},
                  {50, kMakeup, 6.0},
                  {50, kHold, 250.0},
                  {99, kBypass, 1.0}});
  const Bytes saved = plugin.save();
  check("save: header, shared parameters, and bypass",
        saved.size() ==
            kHeaderSize + (kSharedParamCount + 1) * sizeof(StateEntry));
  const auto set_others = [&plugin] {
    plugin.set({{0, kThreshold, -5.0},
                {0, kRatio, 2.0},
                {0, kMakeup, 1.0},
                {0, kHold, 0.0},
                {0, kBypass, 0.0}});
    rescan_count = 0;
  };
  const auto unchanged = [&plugin] {
    return plugin.get(kThreshold) == -5.0 && plugin.get(kRatio) == 2.0 &&
           plugin.get(kMakeup) == 1.0 && plugin.get(kHold) == 0.0 &&
           plugin.get(kBypass) == 0.0 && rescan_count == 0;
  };

  set_others();
  check("load: all values, and the host is told to read them",
        plugin.load(saved) && plugin.get(kThreshold) == -33.0 &&
            plugin.get(kRatio) == 7.0 && plugin.get(kMakeup) == 6.0 &&
            plugin.get(kHold) == 250.0 && plugin.get(kBypass) == 1.0 &&
            rescan_count == 1);

  Bytes truncated = saved, identifier = saved, version = saved, count = saved;
  truncated.resize(100);
  identifier[0] = 'X';
  version[kVersionOffset] = 2;
  const uint32_t huge = 0x7f0000ff;
  std::memcpy(count.data() + kCountOffset, &huge, sizeof(huge));
  const Bytes nan =
      with_value(saved, kThreshold, std::numeric_limits<double>::quiet_NaN());
  for (const auto &[name, state] : {std::pair{"truncated", truncated},
                                    {"wrong identifier", identifier},
                                    {"other format version", version},
                                    {"huge entry count", count},
                                    {"NaN as a value", nan}}) {
    set_others();
    check(std::string("state rejected, values unchanged: ") + name,
          !plugin.load(state) && unchanged());
  }

  std::vector<StateEntry> entries = entries_of(saved);
  set_others();
  check("older state with 2 parameters: defaults for the others",
        plugin.load(with_entries(saved, {entries[0], entries[1]})) &&
            plugin.get(kThreshold) == -33.0 && plugin.get(kRatio) == 7.0 &&
            plugin.get(kMakeup) == 0.0 && plugin.get(kHold) == 0.0 &&
            plugin.get(kBypass) == 0.0);
  entries.push_back({.id = 77, .reserved = 0, .value = 3.0});
  set_others();
  check("newer state with an unknown parameter: the known ones are loaded",
        plugin.load(with_entries(saved, entries)) &&
            plugin.get(kThreshold) == -33.0 && plugin.get(kHold) == 250.0);
}

// ---- Lookahead --------------------------------------------------------------

static void test_lookahead_parameter() {
  const Plugin plugin;
  const clap_plugin_t *p = plugin.get();
  clap_param_info_t info{};
  plugin.params->get_info(p, kLookahead, &info);
  check("lookahead: a list that the host cannot automate",
        info.id == kLookahead && std::string(info.name) == "Lookahead" &&
            info.flags == (CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_ENUM) &&
            info.min_value == 0.0 && info.max_value == 4.0 &&
            info.default_value == 3.0);
  bool ok = true;
  double value = 0.0;
  for (int i = 0; i < 5; ++i) {
    char text[32] = "";
    plugin.params->value_to_text(p, kLookahead, i, text, sizeof(text));
    ok = ok && std::string(text) == kChoices[i].text &&
         plugin.params->text_to_value(p, kLookahead, text, &value) &&
         value == i;
  }
  check("lookahead: texts for all choices", ok);
  check("lookahead: text without a unit, and a length that does not exist",
        plugin.params->text_to_value(p, kLookahead, "10", &value) &&
            value == 4.0 &&
            !plugin.params->text_to_value(p, kLookahead, "3 ms", &value));
}

// The latency must not change while the plugin is active, so a new lookahead
// only requests a restart.
static void test_lookahead_change() {
  Plugin plugin;
  plugin.activate();
  check("lookahead: 5 ms at the start",
        plugin.latency() == 240 && plugin.delay() == 240);
  Stereo audio(100);
  int current = 240;
  for (int choice : {0, 1, 2, 4, 3}) {
    const std::string name = std::string("lookahead ") + kChoices[choice].text;
    const double value = choice;
    restart_count = latency_change_count = 0;
    plugin.process(audio, audio, 0, 100,
                   {{0, kLookahead, value},
                    {20, kLookahead, value},
                    {40, kLookahead, value}});
    plugin.process(audio, audio, 0, 100);
    check(name + ": one restart request, and the old delay until then",
          restart_count == 1 && plugin.latency() == current &&
              plugin.delay() == current);
    plugin.restart();
    current = kChoices[choice].samples;
    check(name + ": delay and latency after the restart",
          plugin.latency() == current && plugin.delay() == current &&
              latency_change_count == 1 && restart_count == 1);
  }

  restart_count = 0;
  plugin.process(audio, audio, 0, 100,
                 {{0, kLookahead, 3.0}, {5, kThreshold, -10.0}});
  check("same lookahead or another parameter: no restart request",
        restart_count == 0);

  const Bytes saved = plugin.save();
  check("state with 10 ms while active: a restart request",
        plugin.load(with_value(saved, kLookahead, 4.0)) &&
            plugin.get(kLookahead) == 4.0 && restart_count == 1 &&
            plugin.latency() == 240);
  plugin.restart(96000.0);
  check("10 ms at 96 kHz: 960 samples",
        plugin.latency() == 960 && plugin.delay() == 960);

  std::vector<StateEntry> entries = entries_of(saved);
  std::erase_if(entries,
                [](const StateEntry &e) { return e.id == kLookahead; });
  check("state from version 0.1.0, without the lookahead: 5 ms",
        plugin.load(with_entries(saved, entries)) &&
            plugin.get(kLookahead) == 3.0);

  plugin.deactivate();
  restart_count = 0;
  const EventList events({{0, kLookahead, 1.0}});
  plugin.params->flush(plugin.get(), events.get(), nullptr);
  check("change while inactive: no restart request",
        restart_count == 0 && plugin.get(kLookahead) == 1.0);
  plugin.activate();
  check("change while inactive: applied by the next activation",
        plugin.latency() == 48 && plugin.delay() == 48);
}

// ---- Threads ----------------------------------------------------------------

// Errors between threads are found only with -DTBCOMP_SANITIZE=thread.
static void test_threads() {
  Plugin plugin;
  plugin.activate();
  const Bytes saved = plugin.save();
  std::atomic<bool> stop = false;
  std::atomic<bool> valid = true;
  std::atomic<int> block_count = 0;
  std::thread audio([&] {
    const Stereo in(std::vector<float>(64, 1.0f));
    Stereo out(64);
    while (!stop) {
      const double step = block_count % 20;
      plugin.process(in, out, 0, 64,
                     {{0, kThreshold, -step}, {32, kLookahead, step / 5.0}});
      valid = valid && std::all_of(out.l.begin(), out.l.end(), [](float v) {
                return std::isfinite(v) && std::fabs(v) <= 1.01f;
              });
      ++block_count;
    }
  });
  const auto end =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  bool ok = true;
  while (std::chrono::steady_clock::now() < end) {
    ok = ok && plugin.load(saved) && plugin.save().size() == saved.size() &&
         std::isfinite(plugin.get(kThreshold)) && plugin.latency() == 240;
    std::this_thread::sleep_for(std::chrono::microseconds(10));
  }
  stop = true;
  audio.join();
  check("state and values used during processing: valid output",
        ok && valid && block_count > 100);
}

int main(int argc, char **argv) {
  if (argc != 3) {
    std::puts("usage: test_clap <plugin binary> <version>");
    return 2;
  }
  void *library = dlopen(argv[1], RTLD_NOW);
  if (library == nullptr) {
    std::printf("FAIL: %s\n", dlerror());
    return 1;
  }
  const auto *entry =
      static_cast<const clap_plugin_entry_t *>(dlsym(library, "clap_entry"));
  if (entry == nullptr || !entry->init(argv[1])) {
    std::puts("FAIL: no usable clap_entry");
    return 1;
  }
  factory = static_cast<const clap_plugin_factory_t *>(
      entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
  test_parameter_list();
  test_processing();
  test_version_parameter(argv[2]);
  test_state();
  test_lookahead_parameter();
  test_lookahead_change();
  test_threads();
  entry->deinit();
  return report();
}
