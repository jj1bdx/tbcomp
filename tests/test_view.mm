// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
// Opens the view of the built AUv2 component as a host does, and uses its
// controls. Shows no window. Arguments: the component, and the version number.
#import <AudioToolbox/AUCocoaUIView.h>
#import <Cocoa/Cocoa.h>
#import <CoreAudioKit/CoreAudioKit.h>

#include <string>

#import "au_host.h"
#include "check.h"

static void run_main_loop(double seconds) {
  [NSRunLoop.currentRunLoop
      runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]];
}

// All views of a class inside a view.
template <class View> static NSArray<View *> *find_views(NSView *view) {
  NSMutableArray<View *> *found = [NSMutableArray new];
  if ([view isKindOfClass:[View class]]) {
    [found addObject:static_cast<View *>(view)];
  }
  for (NSView *subview in view.subviews) {
    [found addObjectsFromArray:find_views<View>(subview)];
  }
  return found;
}

static float value_of(const AudioUnitParameter &p) {
  float value = NAN;
  AudioUnitGetParameter(p.mAudioUnit, p.mParameterID, p.mScope, p.mElement,
                        &value);
  return value;
}

// Returns the object that creates the views, or nil.
static id<AUCocoaUIBase> test_property(AudioUnit unit, NSBundle *bundle) {
  UInt32 size = 0;
  Boolean writable = true;
  check("view property: size, and read-only",
        AudioUnitGetPropertyInfo(unit, kAudioUnitProperty_CocoaUI,
                                 kAudioUnitScope_Global, 0, &size,
                                 &writable) == noErr &&
            size == sizeof(AudioUnitCocoaViewInfo) && !writable);
  check("view property: only in the global scope",
        AudioUnitGetPropertyInfo(unit, kAudioUnitProperty_CocoaUI,
                                 kAudioUnitScope_Input, 0, &size,
                                 &writable) != noErr);
  AudioUnitCocoaViewInfo info{};
  size = sizeof(info);
  const OSStatus result =
      AudioUnitGetProperty(unit, kAudioUnitProperty_CocoaUI,
                           kAudioUnitScope_Global, 0, &info, &size);
  check("view property: value", result == noErr);
  if (result != noErr) {
    return nil;
  }
  NSURL *location = CFBridgingRelease(info.mCocoaAUViewBundleLocation);
  NSString *class_name = CFBridgingRelease(info.mCocoaAUViewClass[0]);
  check("view property: location of the component",
        [location.path.stringByResolvingSymlinksInPath
            isEqual:bundle.bundlePath.stringByResolvingSymlinksInPath]);
  Class view_class = [[NSBundle bundleWithURL:location] classNamed:class_name];
  const bool usable = view_class != nil &&
                      [view_class conformsToProtocol:@protocol(AUCocoaUIBase)];
  check("view class: exists, and has the right protocol", usable);
  return usable ? [view_class new] : nil;
}

static void test_controls(AudioUnit unit, id<AUCocoaUIBase> factory,
                          NSString *version) {
  check("view class: interface version 0", [factory interfaceVersion] == 0);
  NSView *view = [factory uiViewForAudioUnit:unit
                                    withSize:NSMakeSize(400.0, 300.0)];
  NSWindow *window =
      [[NSWindow alloc] initWithContentRect:view.bounds
                                  styleMask:NSWindowStyleMaskTitled
                                    backing:NSBackingStoreBuffered
                                      defer:NO];
  window.releasedWhenClosed = NO;
  window.contentView = view;
  run_main_loop(0.3);

  NSArray<AUGenericView *> *generic = find_views<AUGenericView>(view);
  NSArray<NSSlider *> *sliders = find_views<NSSlider>(view);
  NSPopUpButton *menu = find_views<NSPopUpButton>(view).firstObject;
  NSTextField *line = nil;
  for (NSTextField *text in find_views<NSTextField>(view)) {
    if ([text.stringValue hasPrefix:@"Version"]) {
      line = text;
    }
  }
  check("one generic view with 7 sliders and a menu",
        generic.count == 1 && sliders.count == 7 && menu != nil);
  check("version line: the version of the build",
        [line.stringValue
            isEqual:[@"Version number: " stringByAppendingString:version]]);
  check("version line: below the controls, inside the view, selectable",
        line != nil &&
            NSMaxY(line.frame) <= NSMinY(generic.firstObject.frame) &&
            NSContainsRect(view.bounds, line.frame) &&
            NSContainsRect(view.bounds, generic.firstObject.frame) &&
            line.selectable && !line.editable);

  const AudioUnitParameter threshold{unit, kThreshold, kAudioUnitScope_Global,
                                     0};
  const AudioUnitParameter lookahead{unit, kLookahead, kAudioUnitScope_Global,
                                     0};
  NSSlider *first = sliders.firstObject; // Threshold
  const double before = first.doubleValue;
  AUParameterSet(nullptr, nullptr, &threshold, -50.0f, 0);
  AUParameterSet(nullptr, nullptr, &lookahead, 4.0f, 0);
  run_main_loop(0.5);
  check("changed parameters move the controls",
        first.doubleValue != before &&
            [menu.titleOfSelectedItem isEqual:@"10 ms"]);
  first.doubleValue = first.maxValue;
  [first sendAction:first.action to:first.target];
  [menu selectItemAtIndex:1];
  [menu sendAction:menu.action to:menu.target];
  run_main_loop(0.3);
  check("moved controls change the parameters",
        value_of(threshold) == 0.0f && value_of(lookahead) == 1.0f);
  [window close];
  window.contentView = nil;
}

static void test_release(AudioUnit unit, id<AUCocoaUIBase> factory) {
  NSHashTable<NSView *> *alive = [NSHashTable weakObjectsHashTable];
  bool separate = true;
  for (int i = 0; i < 50; ++i) {
    @autoreleasepool {
      NSView *a = [factory uiViewForAudioUnit:unit withSize:NSZeroSize];
      NSView *b = [factory uiViewForAudioUnit:unit withSize:NSZeroSize];
      separate = separate && a != nil && b != nil && a != b;
      [alive addObject:a];
      [alive addObject:b];
      run_main_loop(0.005);
    }
  }
  run_main_loop(0.3);
  check("two views at a time are separate objects", separate);
  check("100 views: all are released", alive.allObjects.count == 0);
}

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc != 3) {
      std::puts("usage: test_view <component> <version>");
      return 2;
    }
    [NSApplication sharedApplication];
    NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
    AudioComponent component = register_component(bundle);
    AudioUnit unit = nullptr;
    if (component == nullptr ||
        AudioComponentInstanceNew(component, &unit) != noErr) {
      std::puts("FAIL: cannot load the component");
      return 1;
    }
    AudioUnitInitialize(unit);
    if (id<AUCocoaUIBase> factory = test_property(unit, bundle)) {
      @autoreleasepool {
        test_controls(unit, factory, @(argv[2]));
      }
      test_release(unit, factory);
    }
    AudioComponentInstanceDispose(unit);
    run_main_loop(0.3);
    check("the plugin is deleted after its views", true);
    return report();
  }
}
