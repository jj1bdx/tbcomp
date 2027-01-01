// Copyright (c) 2027 Kenji Rikitake
// SPDX-License-Identifier: MIT
//
// The view of the AUv2 version. This header contains no Objective-C.
#pragma once

#include <AudioToolbox/AudioToolbox.h>

// Tells the host which class creates the view, and where its bundle is. The
// host releases both objects.
AudioUnitCocoaViewInfo CopyViewInfo();
