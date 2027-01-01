// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
// AUv2 wrapper: connects dsp::Compressor to an AU host. No DSP in this file.
#include <AudioUnitSDK/AUEffectBase.h>

#include "../core/parameters.h"

class CompressorAU : public ausdk::AUEffectBase {
  using Base = ausdk::AUEffectBase;

public:
  explicit CompressorAU(AudioComponentInstance ci) : Base{ci, true} {
    CreateElements();
    Globals()->UseIndexedParameters(dsp::kParamCount);
    for (UInt32 i = 0; i < dsp::kParamCount; ++i) {
      Globals()->SetParameter(i, static_cast<Float32>(dsp::kParamSpecs[i].def));
    }
  }

  OSStatus Initialize() override {
    AUSDK_Require_noerr(Base::Initialize());
    UpdateCore();
    m_core.prepare(GetSampleRate()); // allocates the delay line
    PropertyChanged(kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0);
    return noErr;
  }

  // In seconds, not samples. The host may ask before Initialize().
  Float64 GetLatency() noexcept AUSDK_RTSAFE override {
    const Float64 rate = GetSampleRate();
    return dsp::Compressor::lookahead_samples(rate) / rate;
  }

  // The base class would bypass without the delay and shift the audio by 5 ms,
  // so the core handles bypass instead.
  bool ShouldBypassEffect() noexcept AUSDK_RTSAFE override { return false; }

  OSStatus Reset(AudioUnitScope scope, AudioUnitElement element) override {
    m_core.reset();
    return Base::Reset(scope, element);
  }

  UInt32 SupportedNumChannels(const AUChannelInfo **outInfo) override {
    static const AUChannelInfo kChannels[] = {{2, 2}};
    if (outInfo != nullptr) {
      *outInfo = kChannels;
    }
    return 1;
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
    return noErr;
  }

  // Audio thread. The base class splits the block at scheduled changes.
  OSStatus ProcessBufferLists(AudioUnitRenderActionFlags &ioActionFlags,
                              const AudioBufferList &in, AudioBufferList &out,
                              UInt32 frames) noexcept AUSDK_RTSAFE override {
    if (in.mNumberBuffers != 2 || out.mNumberBuffers != 2) {
      return kAudioUnitErr_FormatNotSupported;
    }
    UpdateCore();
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
  void UpdateCore() {
    dsp::CompressorParams p = dsp::make_params([this](int id) -> double {
      return GetParameter(static_cast<AudioUnitParameterID>(id));
    });
    p.bypass = IsBypassEffect();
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
    }
    return kAudioUnitParameterUnit_Generic;
  }

  dsp::Compressor m_core;
};

AUSDK_COMPONENT_ENTRY(ausdk::AUBaseFactory, CompressorAU)
