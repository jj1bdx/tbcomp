// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
// CLAP wrapper: connects dsp::Compressor to a CLAP host. No DSP in this file.
#include <clap/clap.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

#include "../core/parameters.h"

namespace {

// ---- Descriptor -----------------------------------------------------------

const char *const kFeatures[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT,
                                 CLAP_PLUGIN_FEATURE_STEREO, nullptr};

const clap_plugin_descriptor_t kDescriptor = {
    .clap_version = CLAP_VERSION_INIT,
    .id = "tokyo.jj1bdx.tbcomp",
    .name = "tbcomp",
    .vendor = "jj1bdx.tokyo",
    .url = "",
    .manual_url = "",
    .support_url = "",
    .version = TBCOMP_VERSION, // set in CMakeLists.txt
    .description = "Compressor using Tisserand-Berviller algorithm",
    .features = kFeatures,
};

// ---- Audio ports extension: one stereo input, one stereo output -----------

uint32_t ports_count(const clap_plugin_t *, bool /*is_input*/) { return 1; }

bool ports_get(const clap_plugin_t *, uint32_t index, bool is_input,
               clap_audio_port_info_t *info) {
  if (index != 0) {
    return false;
  }
  info->id = is_input ? 0 : 1;
  std::snprintf(info->name, sizeof(info->name), "%s",
                is_input ? "Input" : "Output");
  info->flags = CLAP_AUDIO_PORT_IS_MAIN;
  info->channel_count = 2;
  info->port_type = CLAP_PORT_STEREO;
  info->in_place_pair = is_input ? 1 : 0; // host may share the buffers
  return true;
}

const clap_plugin_audio_ports_t kAudioPorts = {.count = ports_count,
                                               .get = ports_get};

// ---- Plugin instance ------------------------------------------------------

// Bypass is a parameter only in CLAP; AUv2 has a property for it. Its ID is far
// from the shared IDs, so that parameters can be added to kParamSpecs. In the
// value array it comes after the shared parameters.
constexpr clap_id kBypassId = 1000;
constexpr int kBypassIndex = dsp::kParamCount;
constexpr int kValueCount = dsp::kParamCount + 1;

// Shows the version of the plugin in the controls that the host draws. It is
// read-only and the last in the list. It has no value in the array, so it is
// not saved and no event changes it.
constexpr clap_id kVersionId = 1001;

clap_id id_of(int index) {
  return index == kBypassIndex ? kBypassId : static_cast<clap_id>(index);
}

// The place in the value array, or -1 if there is no such parameter.
int index_of(clap_id id) {
  if (id == kBypassId) {
    return kBypassIndex;
  }
  return id < dsp::kParamCount ? static_cast<int>(id) : -1;
}

double default_value(int index) {
  return index == kBypassIndex ? 0.0 : dsp::kParamSpecs[index].def;
}

double valid_value(int index, double v) {
  if (index == kBypassIndex) {
    return v >= 1.0 ? 1.0 : 0.0; // stepped: CLAP discards the fraction
  }
  return dsp::clamp_param(index, v);
}

struct Plugin {
  clap_plugin_t plugin{};    // what the host sees
  const clap_host_t *host{}; // for calls to the host
  dsp::Compressor core;      // used only on the audio thread, or when inactive
  std::atomic<double> values[kValueCount]; // shared by both threads

  Plugin() {
    for (int i = 0; i < kValueCount; ++i) {
      values[i].store(default_value(i));
    }
  }
  uint32_t reported_latency = 0;

  // For a change of the lookahead while the plugin is active. Only activate()
  // and deactivate() change the first two, when no audio is running.
  bool active = false;
  double lookahead_ms = 0.0; // in use by the core
  std::atomic<bool> restart_requested = false;

  double value(int index) const {
    return values[index].load(std::memory_order_relaxed);
  }

  void update_core() {
    dsp::CompressorParams p =
        dsp::make_params([this](int id) { return value(id); });
    p.bypass = value(kBypassIndex) != 0.0;
    core.set_params(p);
  }

  double selected_lookahead_ms() const {
    return dsp::lookahead_ms(value(dsp::kLookahead));
  }

  // CLAP requires a constant latency while the plugin is active, so a new
  // lookahead is applied in activate(). Any thread.
  void request_restart_if_needed() {
    if (active && selected_lookahead_ms() != lookahead_ms &&
        !restart_requested.exchange(true)) {
      host->request_restart(host);
    }
  }
};

Plugin *self_of(const clap_plugin_t *p) {
  return static_cast<Plugin *>(p->plugin_data);
}

// ---- Parameters extension -------------------------------------------------

const char *unit_text(dsp::Unit u) {
  switch (u) {
  case dsp::Unit::kDecibels:
    return "dB";
  case dsp::Unit::kRatio:
    return ": 1";
  case dsp::Unit::kMilliseconds:
    return "ms";
  case dsp::Unit::kPercent:
    return "%";
  case dsp::Unit::kChoice: // the text contains the length, not the index
    return "ms";
  }
  return "";
}

uint32_t params_count(const clap_plugin_t *) {
  return kValueCount + 1; // and the version
}

void get_version_info(clap_param_info_t *info) {
  *info = {}; // the only value is 0
  info->id = kVersionId;
  info->flags =
      CLAP_PARAM_IS_READONLY | CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_ENUM;
  std::snprintf(info->name, sizeof(info->name), "Version number");
  std::snprintf(info->module, sizeof(info->module), "About");
}

bool params_get_info(const clap_plugin_t *, uint32_t index,
                     clap_param_info_t *info) {
  if (index == kValueCount) {
    get_version_info(info);
    return true;
  }
  if (index > kValueCount) {
    return false;
  }
  *info = {};
  info->id = id_of(static_cast<int>(index));
  info->flags = CLAP_PARAM_IS_AUTOMATABLE;
  info->default_value = default_value(static_cast<int>(index));
  const char *name = "Bypass";
  if (index == kBypassIndex) {
    info->flags |= CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_BYPASS;
    info->min_value = 0.0;
    info->max_value = 1.0;
  } else {
    const dsp::ParamSpec &spec = dsp::kParamSpecs[index];
    name = spec.name;
    info->min_value = spec.min;
    info->max_value = spec.max;
    if (spec.unit == dsp::Unit::kChoice) {
      // Not automatable, because each change restarts the plugin.
      info->flags = CLAP_PARAM_IS_STEPPED | CLAP_PARAM_IS_ENUM;
    }
  }
  std::snprintf(info->name, sizeof(info->name), "%s", name);
  return true;
}

bool params_get_value(const clap_plugin_t *p, clap_id id, double *value) {
  if (id == kVersionId) {
    *value = 0.0;
    return true;
  }
  const int index = index_of(id);
  if (index < 0) {
    return false;
  }
  *value = self_of(p)->value(index);
  return true;
}

bool params_value_to_text(const clap_plugin_t *, clap_id id, double value,
                          char *out, uint32_t size) {
  if (id == kVersionId) {
    std::snprintf(out, size, "%s", TBCOMP_VERSION);
    return true;
  }
  const int index = index_of(id);
  if (index < 0) {
    return false;
  }
  if (index == kBypassIndex) {
    std::snprintf(out, size, "%s", value >= 1.0 ? "On" : "Off");
  } else if (index == dsp::kLookahead) {
    std::snprintf(out, size, "%.0f %s", dsp::lookahead_ms(value),
                  unit_text(dsp::kParamSpecs[index].unit));
  } else {
    std::snprintf(out, size, "%.2f %s", value,
                  unit_text(dsp::kParamSpecs[index].unit));
  }
  return true;
}

bool params_text_to_value(const clap_plugin_t *, clap_id id, const char *text,
                          double *value) {
  if (id == kVersionId) {
    *value = 0.0;
    return std::strcmp(text, TBCOMP_VERSION) == 0;
  }
  const int index = index_of(id);
  if (index < 0) {
    return false;
  }
  if (index == kBypassIndex) {
    const bool on = std::strcmp(text, "On") == 0;
    if (on || std::strcmp(text, "Off") == 0) {
      *value = on ? 1.0 : 0.0;
      return true;
    }
  }
  char *end = nullptr;
  const double v = std::strtod(text, &end);
  if (end == text || !std::isfinite(v)) {
    return false;
  }
  if (index == dsp::kLookahead) {
    const auto *found = std::ranges::find(dsp::kLookaheadChoicesMs, v);
    if (found == std::end(dsp::kLookaheadChoicesMs)) {
      return false;
    }
    *value = static_cast<double>(found - std::begin(dsp::kLookaheadChoicesMs));
    return true;
  }
  *value = valid_value(index, v);
  return true;
}

void handle_event(Plugin *self, const clap_event_header_t *h) {
  if (h->space_id != CLAP_CORE_EVENT_SPACE_ID ||
      h->type != CLAP_EVENT_PARAM_VALUE) {
    return;
  }
  const auto *ev = reinterpret_cast<const clap_event_param_value_t *>(h);
  const int index = index_of(ev->param_id);
  if (index >= 0) {
    self->values[index].store(valid_value(index, ev->value),
                              std::memory_order_relaxed);
  }
  if (index == dsp::kLookahead) {
    self->request_restart_if_needed();
  }
}

// Called instead of process() when no audio is running.
void params_flush(const clap_plugin_t *p, const clap_input_events_t *in,
                  const clap_output_events_t *) {
  for (uint32_t i = 0; i < in->size(in); ++i) {
    handle_event(self_of(p), in->get(in, i));
  }
}

const clap_plugin_params_t kParams = {
    .count = params_count,
    .get_info = params_get_info,
    .get_value = params_get_value,
    .value_to_text = params_value_to_text,
    .text_to_value = params_text_to_value,
    .flush = params_flush,
};

// ---- State extension: save and restore the values with the project --------

// Format: a header, then `count` entries. The entries carry the parameter ID,
// so a state stays readable when parameters are added: a missing parameter gets
// its default, and an unknown one is ignored. Numbers are little-endian, like
// both CPU types this plugin is built for.
struct StateHeader {
  char magic[4];
  uint32_t version; // change it only if old code cannot read the new layout
  uint32_t count;
};
struct StateEntry {
  uint32_t id;
  uint32_t reserved; // 0
  double value;
};
static_assert(sizeof(StateHeader) == 12 && sizeof(StateEntry) == 16);

constexpr char kStateMagic[4] = {'T', 'B', 'C', 'P'};
constexpr uint32_t kStateVersion = 1;
constexpr uint32_t kMaxStateEntries = 1024;

// The host may transfer fewer bytes per call than requested.
bool write_all(const clap_ostream_t *stream, const void *data, uint64_t size) {
  const char *src = static_cast<const char *>(data);
  for (uint64_t done = 0; done < size;) {
    const int64_t n = stream->write(stream, src + done, size - done);
    if (n <= 0) {
      return false;
    }
    done += static_cast<uint64_t>(n);
  }
  return true;
}

bool read_all(const clap_istream_t *stream, void *data, uint64_t size) {
  char *dst = static_cast<char *>(data);
  for (uint64_t done = 0; done < size;) {
    const int64_t n = stream->read(stream, dst + done, size - done);
    if (n <= 0) {
      return false;
    }
    done += static_cast<uint64_t>(n);
  }
  return true;
}

bool state_save(const clap_plugin_t *p, const clap_ostream_t *stream) {
  StateHeader header{{}, kStateVersion, kValueCount};
  std::copy(std::begin(kStateMagic), std::end(kStateMagic), header.magic);
  if (!write_all(stream, &header, sizeof(header))) {
    return false;
  }
  for (int i = 0; i < kValueCount; ++i) {
    const StateEntry entry{id_of(i), 0, self_of(p)->value(i)};
    if (!write_all(stream, &entry, sizeof(entry))) {
      return false;
    }
  }
  return true;
}

// Changes nothing unless the whole state is valid.
bool state_load(const clap_plugin_t *p, const clap_istream_t *stream) {
  StateHeader header;
  if (!read_all(stream, &header, sizeof(header)) ||
      !std::equal(std::begin(kStateMagic), std::end(kStateMagic),
                  header.magic) ||
      header.version != kStateVersion || header.count > kMaxStateEntries) {
    return false;
  }
  double loaded[kValueCount];
  for (int i = 0; i < kValueCount; ++i) {
    loaded[i] = default_value(i);
  }
  for (uint32_t n = 0; n < header.count; ++n) {
    StateEntry entry;
    if (!read_all(stream, &entry, sizeof(entry)) ||
        !std::isfinite(entry.value)) {
      return false;
    }
    const int index = index_of(entry.id);
    if (index >= 0) {
      loaded[index] = valid_value(index, entry.value);
    }
  }
  Plugin *self = self_of(p);
  for (int i = 0; i < kValueCount; ++i) {
    self->values[i].store(loaded[i], std::memory_order_relaxed);
  }
  self->request_restart_if_needed();

  // The host must read the values again to show them.
  const auto *ext = static_cast<const clap_host_params_t *>(
      self->host->get_extension(self->host, CLAP_EXT_PARAMS));
  if (ext != nullptr && ext->rescan != nullptr) {
    ext->rescan(self->host, CLAP_PARAM_RESCAN_VALUES);
  }
  return true;
}

const clap_plugin_state_t kState = {.save = state_save, .load = state_load};

bool plugin_init(const clap_plugin_t *) { return true; }

void plugin_destroy(const clap_plugin_t *p) { delete self_of(p); }

// ---- Latency and tail extensions -------------------------------------------

// The host delays other tracks by this much to keep everything aligned.
uint32_t latency_get(const clap_plugin_t *p) {
  return static_cast<uint32_t>(self_of(p)->core.latency_samples());
}
const clap_plugin_latency_t kLatency = {.get = latency_get};

// Audio still in the delay line after the input stops.
uint32_t tail_get(const clap_plugin_t *p) { return latency_get(p); }
const clap_plugin_tail_t kTail = {.get = tail_get};

// Main thread, never the audio thread: prepare() allocates the delay line.
bool plugin_activate(const clap_plugin_t *p, double sample_rate,
                     uint32_t /*min_frames*/, uint32_t /*max_frames*/) {
  Plugin *self = self_of(p);
  self->restart_requested.store(false);
  self->lookahead_ms = self->selected_lookahead_ms();
  self->update_core();
  self->core.prepare(sample_rate, self->lookahead_ms);
  self->active = true;

  // The sample count depends on the lookahead and the sample rate, so tell the
  // host if it changed.
  if (latency_get(p) != self->reported_latency) {
    self->reported_latency = latency_get(p);
    const clap_host_t *host = self->host;
    const auto *ext = static_cast<const clap_host_latency_t *>(
        host->get_extension(host, CLAP_EXT_LATENCY));
    if (ext != nullptr && ext->changed != nullptr) {
      ext->changed(host);
    }
  }
  return true;
}
void plugin_deactivate(const clap_plugin_t *p) { self_of(p)->active = false; }
bool plugin_start_processing(const clap_plugin_t *) { return true; }
void plugin_stop_processing(const clap_plugin_t *) {}
void plugin_reset(const clap_plugin_t *p) { self_of(p)->core.reset(); }

// Audio thread: no allocation, locks or I/O.
clap_process_status plugin_process(const clap_plugin_t *p,
                                   const clap_process_t *process) {
  if (process->audio_inputs_count < 1 || process->audio_outputs_count < 1) {
    return CLAP_PROCESS_ERROR;
  }

  const clap_audio_buffer_t &in = process->audio_inputs[0];
  clap_audio_buffer_t &out = process->audio_outputs[0];
  if (in.channel_count != 2 || out.channel_count != 2) {
    return CLAP_PROCESS_ERROR;
  }

  // Split the block at each event, so changes land on the exact sample.
  Plugin *self = self_of(p);
  const clap_input_events_t *events = process->in_events;
  const uint32_t event_count = events->size(events);
  uint32_t next = 0;
  for (uint32_t frame = 0; frame < process->frames_count;) {
    uint32_t end = process->frames_count;
    for (; next < event_count; ++next) {
      const clap_event_header_t *h = events->get(events, next);
      if (h->time > frame) {
        end = std::min(h->time, end);
        break;
      }
      handle_event(self, h);
    }
    self->update_core();
    const float *ip[] = {in.data32[0] + frame, in.data32[1] + frame};
    float *op[] = {out.data32[0] + frame, out.data32[1] + frame};
    self->core.process(ip, op, static_cast<int>(end - frame));
    frame = end;
  }
  // Events that are left when the block is empty.
  for (; next < event_count; ++next) {
    handle_event(self, events->get(events, next));
  }
  out.constant_mask = 0;
  return CLAP_PROCESS_TAIL; // keep running until the delay line is empty
}

const void *plugin_get_extension(const clap_plugin_t *, const char *id) {
  if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0) {
    return &kAudioPorts;
  }
  if (std::strcmp(id, CLAP_EXT_PARAMS) == 0) {
    return &kParams;
  }
  if (std::strcmp(id, CLAP_EXT_STATE) == 0) {
    return &kState;
  }
  if (std::strcmp(id, CLAP_EXT_LATENCY) == 0) {
    return &kLatency;
  }
  if (std::strcmp(id, CLAP_EXT_TAIL) == 0) {
    return &kTail;
  }
  return nullptr;
}

void plugin_on_main_thread(const clap_plugin_t *) {}

// ---- Factory --------------------------------------------------------------

uint32_t factory_count(const clap_plugin_factory_t *) { return 1; }

const clap_plugin_descriptor_t *
factory_descriptor(const clap_plugin_factory_t *, uint32_t index) {
  return index == 0 ? &kDescriptor : nullptr;
}

const clap_plugin_t *factory_create(const clap_plugin_factory_t *,
                                    const clap_host_t *host,
                                    const char *plugin_id) {
  if (!clap_version_is_compatible(host->clap_version) ||
      std::strcmp(plugin_id, kDescriptor.id) != 0) {
    return nullptr;
  }

  auto *self = new Plugin;
  self->host = host;
  self->plugin = {
      .desc = &kDescriptor,
      .plugin_data = self,
      .init = plugin_init,
      .destroy = plugin_destroy,
      .activate = plugin_activate,
      .deactivate = plugin_deactivate,
      .start_processing = plugin_start_processing,
      .stop_processing = plugin_stop_processing,
      .reset = plugin_reset,
      .process = plugin_process,
      .get_extension = plugin_get_extension,
      .on_main_thread = plugin_on_main_thread,
  };
  return &self->plugin;
}

const clap_plugin_factory_t kFactory = {
    .get_plugin_count = factory_count,
    .get_plugin_descriptor = factory_descriptor,
    .create_plugin = factory_create,
};

// ---- Entry point ----------------------------------------------------------

bool entry_init(const char * /*plugin_path*/) { return true; }
void entry_deinit() {}
const void *entry_get_factory(const char *factory_id) {
  return std::strcmp(factory_id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &kFactory
                                                              : nullptr;
}

} // namespace

// The only exported symbol.
extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry = {
    .clap_version = CLAP_VERSION_INIT,
    .init = entry_init,
    .deinit = entry_deinit,
    .get_factory = entry_get_factory,
};
