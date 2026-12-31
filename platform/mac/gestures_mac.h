#pragma once

// Trackpad gestures as macOS events (inject_mac.mm).

#import <CoreGraphics/CoreGraphics.h>

#include "rdacore/input.h"

namespace rdacore::platform {

// The event of a kMagnify, without a place (the caller sets it, and releases
// the event). Null only when the system gives no event.
CGEventRef CreatePinchEvent(const InputEvent& ev);

}  // namespace rdacore::platform
