// CLAP wrapper: connects dsp::Compressor to a CLAP host. No DSP in this file.
#include <clap/clap.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../core/parameters.h"

namespace {

// ---- Descriptor -----------------------------------------------------------

const char *const kFeatures[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT,
                                 CLAP_PLUGIN_FEATURE_STEREO, nullptr};

const clap_plugin_descriptor_t kDescriptor = {
    .clap_version = CLAP_VERSION_INIT,
    .id = "org.k2r.tbcomp",
    .name = "tbcomp",
    .vendor = "k2r.org",
    .url = "",
    .manual_url = "",
    .support_url = "",
    .version = "1.0.0",
    .description = "Stereo compressor",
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

struct Plugin {
  clap_plugin_t plugin{};    // what the host sees
  const clap_host_t *host{}; // unused here; needed for host callbacks
  dsp::Compressor core;      // used only on the audio thread, or when inactive
  std::atomic<double> values[dsp::kParamCount]; // shared by both threads

  Plugin() {
    for (int i = 0; i < dsp::kParamCount; ++i) {
      values[i].store(dsp::kParamSpecs[i].def);
    }
  }
  uint32_t reported_latency = 0;

  void update_core() {
    core.set_params(dsp::make_params(
        [this](int id) { return values[id].load(std::memory_order_relaxed); }));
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
  }
  return "";
}

uint32_t params_count(const clap_plugin_t *) { return dsp::kParamCount; }

bool params_get_info(const clap_plugin_t *, uint32_t index,
                     clap_param_info_t *info) {
  if (index >= dsp::kParamCount) {
    return false;
  }
  const dsp::ParamSpec &spec = dsp::kParamSpecs[index];
  *info = {};
  info->id = index;
  info->flags = CLAP_PARAM_IS_AUTOMATABLE;
  std::snprintf(info->name, sizeof(info->name), "%s", spec.name);
  info->min_value = spec.min;
  info->max_value = spec.max;
  info->default_value = spec.def;
  return true;
}

bool params_get_value(const clap_plugin_t *p, clap_id id, double *value) {
  if (id >= dsp::kParamCount) {
    return false;
  }
  *value = self_of(p)->values[id].load(std::memory_order_relaxed);
  return true;
}

bool params_value_to_text(const clap_plugin_t *, clap_id id, double value,
                          char *out, uint32_t size) {
  if (id >= dsp::kParamCount) {
    return false;
  }
  std::snprintf(out, size, "%.2f %s", value,
                unit_text(dsp::kParamSpecs[id].unit));
  return true;
}

bool params_text_to_value(const clap_plugin_t *, clap_id id, const char *text,
                          double *value) {
  if (id >= dsp::kParamCount) {
    return false;
  }
  char *end = nullptr;
  const double v = std::strtod(text, &end);
  if (end == text || !std::isfinite(v)) {
    return false;
  }
  *value = dsp::clamp_param(static_cast<int>(id), v);
  return true;
}

void handle_event(Plugin *self, const clap_event_header_t *h) {
  if (h->space_id != CLAP_CORE_EVENT_SPACE_ID ||
      h->type != CLAP_EVENT_PARAM_VALUE) {
    return;
  }
  const auto *ev = reinterpret_cast<const clap_event_param_value_t *>(h);
  if (ev->param_id < dsp::kParamCount) {
    self->values[ev->param_id].store(
        dsp::clamp_param(static_cast<int>(ev->param_id), ev->value),
        std::memory_order_relaxed);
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

// ---- State extension: save and restore the value with the project ---------

bool state_save(const clap_plugin_t *p, const clap_ostream_t *stream) {
  double v[dsp::kParamCount];
  for (int i = 0; i < dsp::kParamCount; ++i) {
    v[i] = self_of(p)->values[i].load();
  }
  const char *src = reinterpret_cast<const char *>(v);
  for (uint64_t done = 0; done < sizeof(v);) {
    const int64_t n = stream->write(stream, src + done, sizeof(v) - done);
    if (n <= 0) {
      return false;
    }
    done += static_cast<uint64_t>(n);
  }
  return true;
}

bool state_load(const clap_plugin_t *p, const clap_istream_t *stream) {
  double v[dsp::kParamCount];
  char *dst = reinterpret_cast<char *>(v);
  for (uint64_t done = 0; done < sizeof(v);) {
    const int64_t n = stream->read(stream, dst + done, sizeof(v) - done);
    if (n <= 0) {
      return false;
    }
    done += static_cast<uint64_t>(n);
  }
  for (double x : v) {
    if (!std::isfinite(x)) {
      return false;
    }
  }
  for (int i = 0; i < dsp::kParamCount; ++i) {
    self_of(p)->values[i].store(dsp::clamp_param(i, v[i]));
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
  self_of(p)->update_core();
  self_of(p)->core.prepare(sample_rate);

  // The sample count depends on the sample rate, so tell the host if it
  // changed.
  if (latency_get(p) != self_of(p)->reported_latency) {
    self_of(p)->reported_latency = latency_get(p);
    const clap_host_t *host = self_of(p)->host;
    const auto *ext = static_cast<const clap_host_latency_t *>(
        host->get_extension(host, CLAP_EXT_LATENCY));
    if (ext != nullptr && ext->changed != nullptr) {
      ext->changed(host);
    }
  }
  return true;
}
void plugin_deactivate(const clap_plugin_t *) {}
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
