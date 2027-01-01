// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
// Loads the built AUv2 component for a test. Objective-C++ with ARC.
#pragma once

#import <AudioToolbox/AudioToolbox.h>
#import <Foundation/Foundation.h>

// The parameter IDs, written out instead of taken from the source, because
// saved projects contain these numbers.
enum : AudioUnitParameterID { kThreshold = 0, kLookahead = 7 };

// Registers the component only for this process, so that the test does not use
// an installed version. This also works in tmux, where the system does not find
// installed components. Returns null if the bundle cannot be loaded.
inline AudioComponent register_component(NSBundle *bundle) {
  // Never released, because the component is used until the test ends.
  CFBundleRef loaded =
      CFBundleCreate(kCFAllocatorDefault, (__bridge CFURLRef)bundle.bundleURL);
  if (loaded == nullptr) {
    return nullptr;
  }
  const auto factory = reinterpret_cast<AudioComponentFactoryFunction>(
      CFBundleGetFunctionPointerForName(loaded, CFSTR("CompressorAUFactory")));
  if (factory == nullptr) {
    return nullptr;
  }
  const AudioComponentDescription description{.componentType = 'aufx',
                                              .componentSubType = 'Tbcp',
                                              .componentManufacturer = 'BDXt'};
  return AudioComponentRegister(&description, CFSTR("test: tbcomp"), 1,
                                factory);
}
