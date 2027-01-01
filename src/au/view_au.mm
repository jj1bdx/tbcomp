// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
// The view of the AUv2 version: Apple's generic view, which shows all
// parameters, and a line with the version number below it.
#import <AppKit/AppKit.h>
#import <AudioToolbox/AUCocoaUIView.h>
#import <CoreAudioKit/CoreAudioKit.h>

#include "view_au.h"

// All plugins in a process share the names of Objective-C classes, so this name
// must be unique.
@interface TokyoJj1bdxTbcompViewFactory : NSObject <AUCocoaUIBase>
@end

@implementation TokyoJj1bdxTbcompViewFactory

- (unsigned)interfaceVersion {
  return 0;
}

// The host may show this as the name of the view.
- (NSString *)description {
  return @"tbcomp";
}

// Main thread. The view has a fixed size, so the preferred size is not used.
- (NSView *)uiViewForAudioUnit:(AudioUnit)audioUnit
                      withSize:(NSSize)__unused preferredSize {
  AUGenericView *controls = [[AUGenericView alloc] initWithAudioUnit:audioUnit];
  NSTextField *version =
      [NSTextField labelWithString:@"Version number: " TBCOMP_VERSION];
  version.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
  version.selectable = YES; // so that the user can copy it
  [version sizeToFit];

  const CGFloat margin = 10.0;
  const CGFloat line_height = NSHeight(version.frame) + 2.0 * margin;
  const NSSize size = controls.frame.size;
  NSView *view =
      [[NSView alloc] initWithFrame:NSMakeRect(0.0, 0.0, size.width,
                                               size.height + line_height)];
  // The origin is the lower left corner.
  version.frameOrigin = NSMakePoint(margin, margin);
  controls.frameOrigin = NSMakePoint(0.0, line_height);
  [view addSubview:controls];
  [view addSubview:version];
  return view;
}

@end

AudioUnitCocoaViewInfo CopyViewInfo() {
  Class factory = TokyoJj1bdxTbcompViewFactory.class;
  NSURL *location = [NSBundle bundleForClass:factory].bundleURL;
  return {(__bridge_retained CFURLRef)location,
          {(__bridge_retained CFStringRef)NSStringFromClass(factory)}};
}
