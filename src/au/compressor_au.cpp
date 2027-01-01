// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
// AUv2 wrapper: connects dsp::Compressor to an AU host. No DSP in this file.
#include <AudioUnitSDK/AUEffectBase.h>
#include <dispatch/dispatch.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <mutex>

#include "../core/parameters.h"
#include "view_au.h"

class CompressorAU : public ausdk::AUEffectBase {
  using Base = ausdk::AUEffectBase;

public:
  explicit CompressorAU(AudioComponentInstance ci) : Base{ci, true} {
    CreateElements();
    Globals()->UseIndexedParameters(dsp::kParamCount);
    for (UInt32 i = 0; i < dsp::kParamCount; ++i) {
      Globals()->SetParameter(i, static_cast<Float32>(dsp::kParamSpecs[i].def));
    }

    // Runs on the main thread after ProcessBufferLists() has changed the
    // lookahead. PropertyChanged() calls code of the host, which must not run
    // on the audio thread. The block keeps its own reference to the link.
    m_latency_source = dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_OR, 0,
                                              0, dispatch_get_main_queue());
    const std::shared_ptr<MainThreadLink> link = m_link;
    dispatch_source_set_event_handler(m_latency_source, ^{
      const std::lock_guard lock(link->mutex);
      if (link->au != nullptr) {
        link->au->LatencyChanged();
      }
    });
    dispatch_resume(m_latency_source);
  }

  ~CompressorAU() override {
    {
      const std::lock_guard lock(m_link->mutex);
      m_link->au = nullptr;
    }
    dispatch_source_cancel(m_latency_source);
    dispatch_release(m_latency_source);
  }
  CompressorAU(const CompressorAU &) = delete;
  CompressorAU &operator=(const CompressorAU &) = delete;

  OSStatus Initialize() override {
    AUSDK_Require_noerr(Base::Initialize());
    m_reset_requested = false; // prepare() also resets
    UpdateCore();
    m_lookahead_ms = SelectedLookahead();
    m_core.prepare(GetSampleRate(), m_lookahead_ms); // allocates the delay line
    LatencyChanged();
    return noErr;
  }

  // In seconds, not samples. The host may ask before Initialize(). After a
  // change of the lookahead this is the new value, which the audio has from the
  // next block.
  Float64 GetLatency() noexcept AUSDK_RTSAFE override {
    const Float64 rate = GetSampleRate();
    return dsp::Compressor::lookahead_samples(rate, SelectedLookahead()) / rate;
  }

  // The base class would bypass without the delay and shift the audio, so the
  // core handles bypass instead.
  bool ShouldBypassEffect() noexcept AUSDK_RTSAFE override { return false; }

  // Any thread. The audio thread may be using the core, so it does the reset at
  // the start of the next block.
  OSStatus Reset(AudioUnitScope scope, AudioUnitElement element) override {
    m_reset_requested = true;
    return Base::Reset(scope, element);
  }

  UInt32 SupportedNumChannels(const AUChannelInfo **outInfo) override {
    static const AUChannelInfo kChannels[] = {{2, 2}};
    if (outInfo != nullptr) {
      *outInfo = kChannels;
    }
    return 1;
  }

  // The base class does not know these properties: the plugin's view, and the
  // text for a value of a parameter with ValuesHaveStrings. auval requires the
  // text, in addition to the list from GetParameterValueStrings().
  OSStatus GetPropertyInfo(AudioUnitPropertyID id, AudioUnitScope scope,
                           AudioUnitElement element, UInt32 &outDataSize,
                           bool &outWritable) override {
    if (scope == kAudioUnitScope_Global) {
      outWritable = false;
      switch (id) {
      case kAudioUnitProperty_CocoaUI:
        outDataSize = sizeof(AudioUnitCocoaViewInfo);
        return noErr;
      case kAudioUnitProperty_ParameterStringFromValue:
        outDataSize = sizeof(AudioUnitParameterStringFromValue);
        return noErr;
      case kAudioUnitProperty_ParameterValueFromString:
        outDataSize = sizeof(AudioUnitParameterValueFromString);
        return noErr;
      default:
        break;
      }
    }
    return Base::GetPropertyInfo(id, scope, element, outDataSize, outWritable);
  }

  OSStatus GetProperty(AudioUnitPropertyID id, AudioUnitScope scope,
                       AudioUnitElement element, void *outData) override {
    if (scope == kAudioUnitScope_Global) {
      switch (id) {
      case kAudioUnitProperty_CocoaUI:
        *static_cast<AudioUnitCocoaViewInfo *>(outData) = CopyViewInfo();
        return noErr;
      case kAudioUnitProperty_ParameterStringFromValue:
        return StringFromValue(
            *static_cast<AudioUnitParameterStringFromValue *>(outData));
      case kAudioUnitProperty_ParameterValueFromString:
        return ValueFromString(
            *static_cast<AudioUnitParameterValueFromString *>(outData));
      default:
        break;
      }
    }
    return Base::GetProperty(id, scope, element, outData);
  }

  // The base class would call Reset() when bypass is switched off, which clears
  // the delay line. The core needs no reset, because it also runs in bypass.
  OSStatus SetProperty(AudioUnitPropertyID id, AudioUnitScope scope,
                       AudioUnitElement element, const void *data,
                       UInt32 size) override {
    if (id == kAudioUnitProperty_BypassEffect &&
        scope == kAudioUnitScope_Global) {
      if (size < sizeof(UInt32)) {
        return kAudioUnitErr_InvalidPropertyValue;
      }
      SetBypassEffect(*static_cast<const UInt32 *>(data) != 0);
      return noErr;
    }
    return Base::SetProperty(id, scope, element, data, size);
  }

  // The variable of the base class is not safe to read on the audio thread.
  void SetBypassEffect(bool bypass) override {
    Base::SetBypassEffect(bypass);
    m_bypass = bypass;
  }

  OSStatus GetParameterInfo(AudioUnitScope scope, AudioUnitParameterID id,
                            AudioUnitParameterInfo &info) override {
    if (scope != kAudioUnitScope_Global) {
      return kAudioUnitErr_InvalidScope;
    }
    if (id >= dsp::kParamCount) {
      return kAudioUnitErr_InvalidParameter;
    }
    const dsp::ParamSpec &spec = dsp::kParamSpecs[id];
    info = {};
    info.flags =
        kAudioUnitParameterFlag_IsReadable | kAudioUnitParameterFlag_IsWritable;
    // true: the host releases the string.
    FillInParameterName(info,
                        CFStringCreateWithCString(kCFAllocatorDefault,
                                                  spec.name,
                                                  kCFStringEncodingUTF8),
                        true);
    info.unit = UnitOf(spec.unit);
    info.minValue = static_cast<Float32>(spec.min);
    info.maxValue = static_cast<Float32>(spec.max);
    info.defaultValue = static_cast<Float32>(spec.def);
    if (spec.unit == dsp::Unit::kChoice) {
      // A change interrupts the sound, and AUv2 cannot forbid automation.
      info.flags |= kAudioUnitParameterFlag_ValuesHaveStrings |
                    kAudioUnitParameterFlag_NonRealTime;
    }
    return noErr;
  }

  // The host calls this without outStrings to ask if there are any, and
  // otherwise releases the array.
  OSStatus GetParameterValueStrings(AudioUnitScope scope,
                                    AudioUnitParameterID id,
                                    CFArrayRef *outStrings) override {
    if (scope != kAudioUnitScope_Global || id != dsp::kLookahead) {
      return kAudioUnitErr_InvalidProperty;
    }
    if (outStrings == nullptr) {
      return noErr;
    }
    CFMutableArrayRef strings =
        CFArrayCreateMutable(kCFAllocatorDefault, dsp::kLookaheadChoiceCount,
                             &kCFTypeArrayCallBacks);
    for (const double ms : dsp::kLookaheadChoicesMs) {
      CFStringRef string = CreateLookaheadText(ms);
      CFArrayAppendValue(strings, string);
      CFRelease(string);
    }
    *outStrings = strings;
    return noErr;
  }

  // The base class sets only the parameters that the state contains. A state
  // from before the Lookahead parameter must give the default. NaN marks the
  // parameter as not set yet; the audio thread then keeps its lookahead. With
  // the default as the mark, it could change the lookahead and back.
  OSStatus RestoreState(CFPropertyListRef state) override {
    const Float32 before = GetParameter(dsp::kLookahead);
    Globals()->SetParameter(dsp::kLookahead,
                            std::numeric_limits<Float32>::quiet_NaN());
    const OSStatus result = Base::RestoreState(state);
    if (result != noErr) {
      Globals()->SetParameter(dsp::kLookahead, before);
    } else if (!std::isfinite(GetParameter(dsp::kLookahead))) {
      Globals()->SetParameter(
          dsp::kLookahead,
          static_cast<Float32>(dsp::kParamSpecs[dsp::kLookahead].def));
    }
    if (GetParameter(dsp::kLookahead) != before) {
      LatencyChanged();
    }
    return result;
  }

  // Audio thread. The base class splits the block at scheduled changes.
  OSStatus ProcessBufferLists(AudioUnitRenderActionFlags &ioActionFlags,
                              const AudioBufferList &in, AudioBufferList &out,
                              UInt32 frames) noexcept AUSDK_RTSAFE override {
    if (in.mNumberBuffers != 2 || out.mNumberBuffers != 2) {
      return kAudioUnitErr_FormatNotSupported;
    }
    if (m_reset_requested.exchange(false)) {
      m_core.reset();
    }
    UpdateCore();
    // AUv2 has no call to request a restart, so a new lookahead applies here.
    // Read the parameter only once: RestoreState() may change it meanwhile.
    const Float32 value = GetParameter(dsp::kLookahead);
    if (const double selected = dsp::lookahead_ms(value);
        std::isfinite(value) && selected != m_lookahead_ms) {
      m_lookahead_ms = selected;
      m_core.set_lookahead(selected);
      dispatch_source_merge_data(m_latency_source, 1);
    }
    const float *ip[] = {static_cast<const float *>(in.mBuffers[0].mData),
                         static_cast<const float *>(in.mBuffers[1].mData)};
    float *op[] = {static_cast<float *>(out.mBuffers[0].mData),
                   static_cast<float *>(out.mBuffers[1].mData)};
    m_core.process(ip, op, static_cast<int>(frames));
    // The delay line can still hold sound when the input is already silent.
    ioActionFlags &=
        ~static_cast<UInt32>(kAudioUnitRenderAction_OutputIsSilence);
    return noErr;
  }

private:
  // Lets the main thread find out that the plugin no longer exists. The mutex
  // is recursive to prevent a deadlock if a listener of the host deletes the
  // plugin. That is still not safe: the loop over the listeners in
  // AUBase::PropertyChanged() then goes on with deleted data.
  struct MainThreadLink {
    std::recursive_mutex mutex;
    CompressorAU *au;
  };

  static CFStringRef CreateLookaheadText(double ms) {
    char text[16];
    std::snprintf(text, sizeof(text), "%.0f ms", ms);
    return CFStringCreateWithCString(kCFAllocatorDefault, text,
                                     kCFStringEncodingUTF8);
  }

  // Without inValue, the host asks for the current value. It releases the text.
  OSStatus StringFromValue(AudioUnitParameterStringFromValue &data) {
    if (data.inParamID != dsp::kLookahead) {
      return kAudioUnitErr_InvalidProperty;
    }
    data.outString = CreateLookaheadText(data.inValue != nullptr
                                             ? dsp::lookahead_ms(*data.inValue)
                                             : SelectedLookahead());
    return noErr;
  }

  OSStatus ValueFromString(AudioUnitParameterValueFromString &data) {
    if (data.inParamID != dsp::kLookahead) {
      return kAudioUnitErr_InvalidProperty;
    }
    if (data.inString == nullptr) {
      return kAudioUnitErr_InvalidPropertyValue;
    }
    for (int i = 0; i < dsp::kLookaheadChoiceCount; ++i) {
      CFStringRef text = CreateLookaheadText(dsp::kLookaheadChoicesMs[i]);
      const bool found = CFEqual(text, data.inString);
      CFRelease(text);
      if (found) {
        data.outValue = static_cast<AudioUnitParameterValue>(i);
        return noErr;
      }
    }
    return kAudioUnitErr_InvalidPropertyValue;
  }

  void LatencyChanged() {
    PropertyChanged(kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0);
  }

  double SelectedLookahead() {
    return dsp::lookahead_ms(GetParameter(dsp::kLookahead));
  }

  void UpdateCore() {
    dsp::CompressorParams p = dsp::make_params([this](int id) -> double {
      return GetParameter(static_cast<AudioUnitParameterID>(id));
    });
    p.bypass = m_bypass;
    m_core.set_params(p);
  }

  static AudioUnitParameterUnit UnitOf(dsp::Unit u) {
    switch (u) {
    case dsp::Unit::kDecibels:
      return kAudioUnitParameterUnit_Decibels;
    case dsp::Unit::kRatio:
      return kAudioUnitParameterUnit_Ratio;
    case dsp::Unit::kMilliseconds:
      return kAudioUnitParameterUnit_Milliseconds;
    case dsp::Unit::kPercent:
      return kAudioUnitParameterUnit_Percent;
    case dsp::Unit::kChoice:
      return kAudioUnitParameterUnit_Indexed;
    }
    return kAudioUnitParameterUnit_Generic;
  }

  dsp::Compressor m_core;
  double m_lookahead_ms = dsp::Compressor::kLookaheadMs; // in use by m_core
  std::atomic<bool> m_reset_requested = false;
  std::atomic<bool> m_bypass = false;
  std::shared_ptr<MainThreadLink> m_link{new MainThreadLink{{}, this}};
  dispatch_source_t m_latency_source = nullptr;
};

AUSDK_COMPONENT_ENTRY(ausdk::AUBaseFactory, CompressorAU)
