#include "include/ISS.h"
#include "event_serialize.h"

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGEventTypes.h>
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <float.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const CGEventField kCGSEventTypeField = (CGEventField)55;
static const CGEventField kCGEventGestureHIDType = (CGEventField)110;
static const CGEventField kCGEventGestureSwipeMotion = (CGEventField)123;
static const CGEventField kCGEventGestureSwipeProgress = (CGEventField)124;
static const CGEventField kCGEventGestureSwipePositionX = (CGEventField)125;
static const CGEventField kCGEventGestureSwipeVelocityX = (CGEventField)129;
static const CGEventField kCGEventGestureSwipeVelocityY = (CGEventField)130;
static const CGEventField kCGEventGesturePhase = (CGEventField)132;
static const CGEventField kCGEventGesturePhaseAlias = (CGEventField)134;
static const CGEventField kCGEventGestureZoomDeltaY = (CGEventField)138;
static const CGEventField kCGEventSourceUnixProcessIDAlias = (CGEventField)169;

// See IOHIDEventType enum in IOHIDFamily
static const uint32_t kIOHIDEventTypeDockSwipe = 23;

typedef uint32_t CGSEventType;
enum {
    kCGSEventScrollWheel = 22,
    kCGSEventZoom = 28,
    kCGSEventGesture = 29,
    kCGSEventDockControl = 30,
    kCGSEventFluidTouchGesture = 31,
};

typedef CF_ENUM(uint8_t, CGSGesturePhase) {
    kCGSGesturePhaseNone = 0,
    kCGSGesturePhaseBegan = 1,
    kCGSGesturePhaseChanged = 2,
    kCGSGesturePhaseEnded = 4,
    kCGSGesturePhaseCancelled = 8,
    kCGSGesturePhaseMayBegin = 128,
};

// Limited subset of motion constants observed in synthetic Dock swipe traces.
typedef CF_ENUM(uint16_t, CGGestureMotion) {
    kCGGestureMotionHorizontal = 1,
};

// "type" of a space in CGSCopyManagedDisplaySpaces; ordinary desktops are 0.
static const int kCGSSpaceTypeFullScreen = 4;

typedef int32_t CGSConnectionID;
typedef uint64_t CGSSpaceID;

extern CFArrayRef CGSCopyManagedDisplaySpaces(CGSConnectionID connection, CFStringRef display) __attribute__((weak_import));
extern CFStringRef CGSCopyActiveMenuBarDisplayIdentifier(CGSConnectionID connection) __attribute__((weak_import));
extern CGSConnectionID CGSMainConnectionID(void) __attribute__((weak_import));
extern CGSSpaceID CGSGetActiveSpace(CGSConnectionID connection) __attribute__((weak_import));
extern CFArrayRef CGSCopySpacesForWindows(CGSConnectionID connection, int mask, CFArrayRef windowIDs) __attribute__((weak_import));
extern AXError _AXUIElementGetWindow(AXUIElementRef element, CGWindowID *outWindowId) __attribute__((weak_import));

static CFMachPortRef globalTap = NULL;
static CFRunLoopSourceRef globalSource = NULL;


// Overlay detection state
static bool overlayDetectionEnabled = false;

// Swipe override state
static bool swipeOverrideEnabled = false;
static bool swipeTracking = false;
static bool swipeFired = false;
// Copy of the Began event we hid from the Dock; sent on if the swipe hits an edge
static CGEventRef swipeBeganEvent = NULL;

// On macOS 27.0 our swipes re-enter the tap with sourcePid == 0, exactly like a
// real trackpad swipe, so they are counted out instead. Later releases (seen on
// 27.3.1) keep our pid; once one of ours arrives that way the count is retired,
// because counting could let a real trackpad event slip past the override.
static unsigned int syntheticEventsToPassThrough = 0;
static bool ownEventsCarryPid = false;

// Gesture speed state
static double gestureSpeed = 2000.0;

// Set when someone else has gestured since our last swipe: another tool, or the
// user on a trackpad we do not intercept. Our prediction no longer holds then.
static bool movedByOthers = false;

// Goes up each time the user switches space, by shortcut or by swipe. Switches
// that follow an app, and those macOS makes itself, do not count.
static unsigned long userSwitchCount = 0;

static ISSSwitchCallback switchCallback = NULL;

// Predictions dictionary: DisplayID (CFStringRef) -> Index (CFNumberRef)
static CFMutableDictionaryRef predictionsDict = NULL;

// While our own gestures are still being animated, CGS reports an
// intermediate space and the Dock fires space-change notifications for each
// hop. Trusting either during a burst makes us overshoot past the last space,
// which on macOS 27 wedges the Dock (black screen) until it times out. Keep
// predictions authoritative until the Dock has been quiet for this long.
static const double kPredictionTTL = 1.0;
static double lastOwnGestureAt = 0.0;

static double iss_monotonic_seconds(void) {
    static mach_timebase_info_data_t timebase;
    if (timebase.denom == 0) {
        mach_timebase_info(&timebase);
    }
    return (double)mach_absolute_time() * (double)timebase.numer
           / (double)timebase.denom / 1e9;
}

static bool gestures_in_flight(void) {
    return lastOwnGestureAt != 0.0
        && iss_monotonic_seconds() - lastOwnGestureAt < kPredictionTTL;
}

static bool get_prediction(const char *displayID, unsigned int *outIndex) {
    if (!displayID || !predictionsDict) {
        return false;
    }
    if (!gestures_in_flight()) {
        CFDictionaryRemoveAllValues(predictionsDict);
        return false;
    }
    
    CFStringRef key = CFStringCreateWithCString(NULL, displayID, kCFStringEncodingUTF8);
    const void *value = CFDictionaryGetValue(predictionsDict, key);
    CFRelease(key);

    if (value) {
        CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, outIndex);
        return true;
    }
    return false;
}

static void set_prediction(const char *displayID, unsigned int index) {
    if (!displayID || !predictionsDict) {
        return;
    }
    
    CFStringRef key = CFStringCreateWithCString(NULL, displayID, kCFStringEncodingUTF8);
    CFNumberRef val = CFNumberCreate(NULL, kCFNumberIntType, &index);
    CFDictionarySetValue(predictionsDict, key, val);
    CFRelease(key);
    CFRelease(val);
}

static bool extract_space_info_from_display(CFDictionaryRef displayDict,
                                            CGSSpaceID activeSpace,
                                            bool hasActiveSpace,
                                            ISSSpaceInfo *outInfo);
static bool load_space_info_for_display(ISSSpaceInfo *info, bool useCursorDisplay);
static bool iss_perform_switch_gesture(const char *displayID, ISSDirection direction, double velocity);
static uint64_t effective_current_space(const ISSSpaceInfo *info, unsigned int *outIndex);
bool iss_space_index_for_id(const uint64_t *spaceIds, unsigned int spaceCount,
                            uint64_t spaceId, unsigned int *outIndex);
static bool send_switch(const ISSSpaceInfo *info, unsigned int targetIndex, int attempts);
static bool switch_after_overlay_closes(const char *displayID, const unsigned int *target, int steps);
static bool iss_should_block_switch(const ISSSpaceInfo *info, ISSDirection direction);
static bool iss_switch_to_index_with_info(const ISSSpaceInfo *info, unsigned int targetIndex);

static ISSDirection iss_direction_from_gesture_value(double value) {
    // Map the intercepted gesture value to the app's logical direction.
    return value > 0.0 ? ISSDirectionRight : ISSDirectionLeft;
}

// Stop overriding the current swipe and let the Dock handle the rest of it, so the
// user gets the native edge bounce. The Dock never saw the Began we hid, so send it
// first; CGEventTapPostEvent inserts after our tap, so it won't re-enter.
static void hand_swipe_to_dock(CGEventTapProxy proxy) {
    swipeTracking = false;
    swipeFired = false;
    // The user may still turn around and switch natively
    movedByOthers = true;
    if (!swipeBeganEvent) return;

    CGEventTapPostEvent(proxy, swipeBeganEvent);
    CFRelease(swipeBeganEvent);
    swipeBeganEvent = NULL;

    // The Dock ignores a DockControl event without a companion gesture event
    CGEventRef companion = CGEventCreate(NULL);
    if (companion) {
        CGEventSetIntegerValueField(companion, kCGSEventTypeField, kCGSEventGesture);
        CGEventTapPostEvent(proxy, companion);
        CFRelease(companion);
    }
}

// Returns false if there is no space that way and the Dock should have the swipe.
// While one of our switches is under way the edge is only predicted, and a native
// gesture would get in its way, so the swipe is dropped instead.
static bool swipe_override_switch(ISSDirection dir) {
    return iss_switch(dir) || iss_is_switch_pending();
}

static CGEventRef eventTapCallback(CGEventTapProxy proxy, CGEventType type,
                                   CGEventRef event, void *refcon) {
    (void)refcon;

    // Re-enable if the system disabled our tap for being too slow
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (globalTap) CGEventTapEnable(globalTap, true);
        // Anything we posted while disabled never reaches us, so stop waiting for it
        syntheticEventsToPassThrough = 0;
        return event;
    }

    CGSEventType eventType =
        (CGSEventType)CGEventGetIntegerValueField(event, kCGSEventTypeField);
    if (eventType != kCGSEventDockControl && eventType != kCGSEventGesture) {
        return event;
    }

    // Real gestures from the trackpad report sourcePid 0; anything else is
    // synthetic -- ours, or another tool's.
    const pid_t sourcePid = (pid_t)CGEventGetIntegerValueField(event, kCGEventSourceUnixProcessID);
    if (sourcePid == getpid()) {
        ownEventsCarryPid = true;
        syntheticEventsToPassThrough = 0;
        return event;
    }
    const bool isDockSwipe = eventType == kCGSEventDockControl
        && CGEventGetIntegerValueField(event, kCGEventGestureHIDType) == kIOHIDEventTypeDockSwipe;
    const bool isHorizontal =
        CGEventGetIntegerValueField(event, kCGEventGestureSwipeMotion) == kCGGestureMotionHorizontal;
    const bool startsSwitch = isDockSwipe && isHorizontal
        && CGEventGetIntegerValueField(event, kCGEventGesturePhase) == kCGSGesturePhaseBegan;
    if (sourcePid != 0) {
        if (eventType == kCGSEventDockControl) {
            movedByOthers = true;
        }
        if (startsSwitch) userSwitchCount++;
        return event;
    }

    // Our own events come back within milliseconds; a count left over after the
    // burst would let real trackpad swipes slip past the override
    if (syntheticEventsToPassThrough > 0 && !gestures_in_flight()) {
        syntheticEventsToPassThrough = 0;
    }
    if (syntheticEventsToPassThrough > 0) {
        syntheticEventsToPassThrough--;
        return event;
    }

    if (isDockSwipe && (!swipeOverrideEnabled || !isHorizontal)) {
        movedByOthers = true;
    }

    if (!swipeOverrideEnabled) {
        if (startsSwitch) userSwitchCount++;
        return event;
    }

    if (eventType == kCGSEventDockControl) {
        uint32_t hidType =
            (uint32_t)CGEventGetIntegerValueField(event, kCGEventGestureHIDType);
        if (hidType != kIOHIDEventTypeDockSwipe) return event;

        uint16_t motion =
            (uint16_t)CGEventGetIntegerValueField(event, kCGEventGestureSwipeMotion);
        if (motion != kCGGestureMotionHorizontal) return event;

        CGSGesturePhase phase =
            (CGSGesturePhase)CGEventGetIntegerValueField(event, kCGEventGesturePhase);

        switch (phase) {
        case kCGSGesturePhaseBegan:
            if (iss_is_expose_active()) return event;
            swipeTracking = true;
            swipeFired = false;
            if (swipeBeganEvent) CFRelease(swipeBeganEvent);
            swipeBeganEvent = CGEventCreateCopy(event);
            return NULL;

        case kCGSGesturePhaseChanged: {
            if (!swipeTracking) return event;
            if (!swipeFired) {
                double progress =
                    CGEventGetDoubleValueField(event, kCGEventGestureSwipeProgress);
                if (progress != 0.0) {
                    ISSDirection dir = iss_direction_from_gesture_value(progress);
                    swipeFired = true;
                    if (!swipe_override_switch(dir)) {
                        hand_swipe_to_dock(proxy);
                        return event;
                    }
                }
            }
            return NULL;
        }

        case kCGSGesturePhaseEnded: {
            if (!swipeTracking) return event;
            if (!swipeFired) {
                double velocity =
                    CGEventGetDoubleValueField(event, kCGEventGestureSwipeVelocityX);
                if (velocity != 0.0) {
                    ISSDirection dir = iss_direction_from_gesture_value(velocity);
                    swipeFired = true;
                    if (!swipe_override_switch(dir)) {
                        hand_swipe_to_dock(proxy);
                        return event;
                    }
                }
            }
            swipeTracking = false;
            swipeFired = false;
            if (iss_requires_event_augmentation()) {
                // On macOS 27 the Dock needs the real ended event to close its gesture
                // state; zero the motion so it doesn't switch a second time
                CGEventSetDoubleValueField(event, kCGEventGestureSwipeProgress, 0.0);
                CGEventSetDoubleValueField(event, kCGEventGestureSwipeVelocityX, 0.0);
                CGEventSetDoubleValueField(event, kCGEventGestureSwipeVelocityY, 0.0);
                return event;
            }
            return NULL;
        }

        case kCGSGesturePhaseCancelled:
            if (!swipeTracking) return event;
            swipeTracking = false;
            swipeFired = false;
            return NULL;

        default:
            return swipeTracking ? NULL : event;
        }
    }

    // Suppress companion gesture events during active swipe tracking
    if (eventType == kCGSEventGesture && swipeTracking) {
        return NULL;
    }

    return event;
}

static bool cgs_symbols_available(void) {
    return (&CGSMainConnectionID != NULL) &&
           (&CGSGetActiveSpace != NULL) &&
           (&CGSCopyManagedDisplaySpaces != NULL);
}

static bool extract_space_info_from_display(CFDictionaryRef displayDict,
                                            CGSSpaceID activeSpace,
                                            bool hasActiveSpace,
                                            ISSSpaceInfo *outInfo) {
    if (!displayDict || !outInfo) {
        return false;
    }

    memset(outInfo->displayID, 0, sizeof(outInfo->displayID));
    memset(outInfo->spaceIds, 0, sizeof(outInfo->spaceIds));
    CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(displayDict, CFSTR("Display Identifier"));
    if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID()) {
        CFStringGetCString(identifier, outInfo->displayID, sizeof(outInfo->displayID), kCFStringEncodingUTF8);
    }

    const void *spacesValue = CFDictionaryGetValue(displayDict, CFSTR("Spaces"));
    if (!spacesValue || CFGetTypeID(spacesValue) != CFArrayGetTypeID()) {
        return false;
    }

    // Try to get current space from display dict (more accurate per-display)
    CGSSpaceID displayActiveSpace = 0;
    const void *currentSpaceValue = CFDictionaryGetValue(displayDict, CFSTR("Current Space"));
    if (currentSpaceValue && CFGetTypeID(currentSpaceValue) == CFDictionaryGetTypeID()) {
        CFDictionaryRef currentSpaceDict = (CFDictionaryRef)currentSpaceValue;
        CFNumberRef currentSpaceID = (CFNumberRef)CFDictionaryGetValue(currentSpaceDict, CFSTR("id64"));
        if (currentSpaceID && CFGetTypeID(currentSpaceID) == CFNumberGetTypeID()) {
            CFNumberGetValue(currentSpaceID, kCFNumberSInt64Type, &displayActiveSpace);
        }
    }
    
    // Use display-specific active space if available, otherwise use global
    CGSSpaceID targetActiveSpace = displayActiveSpace != 0 ? displayActiveSpace : activeSpace;
    bool hasTargetActiveSpace = displayActiveSpace != 0 || hasActiveSpace;

    CFArrayRef spaces = (CFArrayRef)spacesValue;
    const CFIndex spaceCount = CFArrayGetCount(spaces);

    unsigned int totalSpaces = 0;
    unsigned int activeIndex = 0;
    bool foundActive = false;

    for (CFIndex i = 0; i < spaceCount; i++) {
        const void *spaceValue = CFArrayGetValueAtIndex(spaces, i);
        if (!spaceValue || CFGetTypeID(spaceValue) != CFDictionaryGetTypeID()) {
            continue;
        }

        CFDictionaryRef spaceDict = (CFDictionaryRef)spaceValue;
        CFNumberRef idNumber = (CFNumberRef)CFDictionaryGetValue(spaceDict, CFSTR("id64"));
        if (!idNumber || CFGetTypeID(idNumber) != CFNumberGetTypeID()) {
            continue;
        }

        CGSSpaceID candidate = 0;
        if (CFNumberGetValue(idNumber, kCFNumberSInt64Type, &candidate)) {
            if (!foundActive && hasTargetActiveSpace && candidate == targetActiveSpace) {
                activeIndex = totalSpaces;
                foundActive = true;
            }
            if (totalSpaces < ISS_MAX_SPACES) {
                outInfo->spaceIds[totalSpaces] = candidate;
            }
            totalSpaces++;
        }
    }

    if (totalSpaces == 0 || (hasTargetActiveSpace && !foundActive)) {
        return false;
    }

    outInfo->spaceCount = totalSpaces;
    outInfo->currentIndex = foundActive ? activeIndex : 0;
    return true;
}

static bool load_space_info_for_display(ISSSpaceInfo *info, bool useCursorDisplay) {
    if (!cgs_symbols_available()) {
        fprintf(stderr, "ISS: required CGS symbols missing\n");
        return false;
    }

    CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        fprintf(stderr, "ISS: CGSMainConnectionID returned 0\n");
        return false;
    }

    CGSSpaceID activeSpace = 0;
    bool hasActiveSpace = false;
    if (&CGSGetActiveSpace != NULL) {
        activeSpace = CGSGetActiveSpace(connection);
        if (activeSpace != 0) {
            hasActiveSpace = true;
        } else {
            fprintf(stderr, "ISS: CGSGetActiveSpace returned 0\n");
            return false;
        }
    }

    // Get display identifier based on mode
    CFStringRef activeDisplayIdentifier = NULL;
    
    if (useCursorDisplay) {
        // Get display where cursor is located
        CGEventRef tempEvent = CGEventCreate(NULL);
        if (tempEvent) {
            CGPoint cursorLocation = CGEventGetLocation(tempEvent);
            CFRelease(tempEvent);

            CGDirectDisplayID cursorDisplay = 0;
            uint32_t cursorDisplayCount = 0;

            if (CGGetDisplaysWithPoint(cursorLocation, 1, &cursorDisplay, &cursorDisplayCount) == kCGErrorSuccess && cursorDisplayCount > 0) {
                CFUUIDRef displayUUID = CGDisplayCreateUUIDFromDisplayID(cursorDisplay);
                if (displayUUID) {
                    activeDisplayIdentifier = CFUUIDCreateString(NULL, displayUUID);
                    CFRelease(displayUUID);
                }
            }
        }
    } else {
        // Get menubar display
        if (&CGSCopyActiveMenuBarDisplayIdentifier != NULL) {
            activeDisplayIdentifier = CGSCopyActiveMenuBarDisplayIdentifier(connection);
        }
    }

    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection, activeDisplayIdentifier);
    if (!displays && activeDisplayIdentifier) {
        displays = CGSCopyManagedDisplaySpaces(connection, NULL);
    }
    if (!displays) {
        if (activeDisplayIdentifier) {
            CFRelease(activeDisplayIdentifier);
        }
        return false;
    }

    const CFIndex displayCount = CFArrayGetCount(displays);
    CFDictionaryRef targetDisplay = NULL;
    CFDictionaryRef fallbackDisplay = NULL;

    for (CFIndex i = 0; i < displayCount; i++) {
        const void *displayValue = CFArrayGetValueAtIndex(displays, i);
        if (!displayValue || CFGetTypeID(displayValue) != CFDictionaryGetTypeID()) {
            continue;
        }

        CFDictionaryRef displayDict = (CFDictionaryRef)displayValue;

        if (!fallbackDisplay) {
            fallbackDisplay = displayDict;
        }

        if (!activeDisplayIdentifier || targetDisplay) {
            continue;
        }

        CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(displayDict, CFSTR("Display Identifier"));
        if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID() && CFEqual(identifier, activeDisplayIdentifier)) {
            targetDisplay = displayDict;
        }
    }

    if (!targetDisplay) {
        targetDisplay = fallbackDisplay;
    }

    bool success = false;
    if (targetDisplay) {
        success = extract_space_info_from_display(targetDisplay, activeSpace, hasActiveSpace, info);
    }

    if (activeDisplayIdentifier) {
        CFRelease(activeDisplayIdentifier);
    }
    CFRelease(displays);

    return success;
}

unsigned int iss_get_all_space_info(ISSSpaceInfo *infos, unsigned int capacity) {
    if (!infos || !cgs_symbols_available()) return 0;
    CFArrayRef displays = CGSCopyManagedDisplaySpaces(CGSMainConnectionID(), NULL);
    if (!displays) return 0;

    unsigned int count = 0;
    for (CFIndex i = 0; i < CFArrayGetCount(displays) && count < capacity; i++) {
        CFTypeRef display = CFArrayGetValueAtIndex(displays, i);
        if (display && CFGetTypeID(display) == CFDictionaryGetTypeID()
            && extract_space_info_from_display((CFDictionaryRef)display, 0, false, &infos[count])) {
            count++;
        }
    }
    CFRelease(displays);
    return count;
}

static const size_t kDisplayUUIDLength = 36;

CGDirectDisplayID iss_display_for_id(const char *displayID) {
    // With "Displays have separate Spaces" off the one entry is called "Main",
    // which stands for all of them.
    if (!displayID || strlen(displayID) != kDisplayUUIDLength) return kCGNullDirectDisplay;
    CFStringRef string = CFStringCreateWithCString(NULL, displayID, kCFStringEncodingUTF8);
    if (!string) return kCGNullDirectDisplay;
    CFUUIDRef uuid = CFUUIDCreateFromString(NULL, string);
    CFRelease(string);
    if (!uuid) return kCGNullDirectDisplay;
    CGDirectDisplayID display = CGDisplayGetDisplayIDFromUUID(uuid);
    CFRelease(uuid);
    // A display that is not connected gets a made-up id.
    return CGDisplayIsOnline(display) ? display : kCGNullDirectDisplay;
}

/** @brief Aims a swipe at a display the pointer is not on.
 *
 * The Dock switches the display a swipe event is located on, which normally is
 * where the pointer is. Placing the event on another display switches that one
 * and leaves the pointer alone.
 *
 * @param outNeeded Whether the event has to be moved to outPoint.
 * @return false if the display is gone; a swipe would switch some other one.
 */
static bool aim_for_display(const char *displayID, CGPoint *outPoint, bool *outNeeded) {
    *outNeeded = false;
    // No display in particular, or all of them ("Main").
    if (!displayID || strlen(displayID) != kDisplayUUIDLength) return true;

    CGDirectDisplayID display = iss_display_for_id(displayID);
    if (display == kCGNullDirectDisplay) return false;
    CGEventRef event = CGEventCreate(NULL);
    if (!event) return false;
    CGPoint pointer = CGEventGetLocation(event);
    CFRelease(event);

    CGRect bounds = CGDisplayBounds(display);
    *outNeeded = !CGRectContainsPoint(bounds, pointer);
    *outPoint = CGPointMake(CGRectGetMidX(bounds), CGRectGetMidY(bounds));
    return true;
}

static bool iss_should_block_switch(const ISSSpaceInfo *info, ISSDirection direction) {
    if (!info) {
        return false;
    }
    if (info->spaceCount == 0) {
        return true;
    }

    unsigned int predicted;
    unsigned int current = get_prediction(info->displayID, &predicted) ? predicted : info->currentIndex;

    if (direction == ISSDirectionLeft) {
        return current == 0;
    }

    return current + 1 >= info->spaceCount;
}

bool iss_can_move(ISSSpaceInfo info, ISSDirection direction) {
    return !iss_should_block_switch(&info, direction);
}

/** @brief Minimal signed swipe progress for every gesture phase.
 *
 * A small nonzero value minimizes visible travel while retaining direction;
 * velocity still commits the gesture.
 */
double iss_swipe_progress_for_phase(CGSGesturePhase phase, ISSDirection direction) {
    (void)phase;
    const bool isRight = (direction == ISSDirectionRight);
    const double magnitude = 0.000016;
    return isRight ? magnitude : -magnitude;
}

// The fling on the ended phase is what commits the switch on macOS 27. The payload
// field is 16.16 fixed point (max ~32767), so larger speed settings must not reach it.
static const double kModernFlingVelocity = 9999.0;
// Slower flings animate the switch, so the speed setting applies below this; from
// here up the switch is as quick as with kModernFlingVelocity.
static const double kModernAnimatedFlingLimit = 100.0;

/** @brief Velocity to post on macOS 27 for a requested gesture speed. */
double iss_modern_fling_for_velocity(double velocity) {
    return velocity > 0.0 && velocity < kModernAnimatedFlingLimit ? velocity : kModernFlingVelocity;
}

// Cached natural scrolling preference; -1 means re-read it
static int naturalScrolling = -1;

// Posted by System Settings when the natural scrolling checkbox is toggled
static void natural_scrolling_changed(CFNotificationCenterRef center, void *observer,
                                      CFNotificationName name, const void *object,
                                      CFDictionaryRef userInfo) {
    (void)center;
    (void)observer;
    (void)name;
    (void)object;
    (void)userInfo;
    CFPreferencesAppSynchronize(kCFPreferencesAnyApplication);
    naturalScrolling = -1;
}

// On macOS 27 right is negative, and the Dock reads the posted sign through the
// natural scrolling preference, so it flips again with natural scrolling off.
static double iss_modern_swipe_sign(ISSDirection direction) {
    if (naturalScrolling < 0) {
        Boolean valid = false;
        Boolean natural = CFPreferencesGetAppBooleanValue(CFSTR("com.apple.swipescrolldirection"),
                                                          kCFPreferencesAnyApplication, &valid);
        naturalScrolling = (!valid || natural) ? 1 : 0;
    }
    const double sign = (direction == ISSDirectionRight) ? -1.0 : 1.0;
    return naturalScrolling ? sign : -sign;
}

static bool iss_post_modern_dock_swipe(CGSGesturePhase phase, ISSDirection direction,
                                       double velocity, const CGPoint *aim) {
    const double sign = iss_modern_swipe_sign(direction);

    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) {
        return false;
    }
    if (aim) CGEventSetLocation(ev, *aim);
    CGEventSetIntegerValueField(ev, kCGSEventTypeField, kCGSEventDockControl);
    CGEventSetIntegerValueField(ev, kCGEventGestureHIDType, kIOHIDEventTypeDockSwipe);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhase, phase);
    CGEventSetIntegerValueField(ev, kCGEventGestureSwipeMotion, kCGGestureMotionHorizontal);
    // Near-zero progress (the smallest non-zero 16.16 value) leaves nothing to animate.
    // Full progress switches too, but the previous space flashes before it lands.
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeProgress, sign * 0.000016);
    // Fields a real trackpad swipe carries (from FasterSwiper's traces).
    CGEventSetIntegerValueField(ev, kCGEventGesturePhaseAlias, phase);
    CGEventSetDoubleValueField(ev, kCGEventGestureZoomDeltaY, 3.0);
    CGEventSetDoubleValueField(ev, kCGEventSourceUnixProcessIDAlias, (double)mach_absolute_time());
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipePositionX, 0.1);
    // Match FasterSwiper: only the Ended event carries velocity.
    if (phase == kCGSGesturePhaseEnded) {
        CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityX, 
                                   sign * iss_modern_fling_for_velocity(velocity));
    }

    CGEventRef augmented = iss_augment_dock_swipe_event(ev);
    CFRelease(ev);
    if (!augmented) {
        return false;
    }

    // The Dock ignores a DockControl event without a companion gesture event
    CGEventRef companion = CGEventCreate(NULL);
    if (!companion) {
        CFRelease(augmented);
        return false;
    }
    CGEventSetIntegerValueField(companion, kCGSEventTypeField, kCGSEventGesture);

    if (globalTap && !ownEventsCarryPid) {
        syntheticEventsToPassThrough += 2;
    }
    CGEventPost(kCGSessionEventTap, augmented);
    CGEventPost(kCGSessionEventTap, companion);
    CFRelease(augmented);
    CFRelease(companion);
    return true;
}

static bool iss_post_dock_swipe(CGSGesturePhase phase, ISSDirection direction, double velocity,
                                const CGPoint *aim) {
    if (iss_requires_event_augmentation()) {
        return iss_post_modern_dock_swipe(phase, direction, velocity, aim);
    }

    const bool isRight = (direction == ISSDirectionRight);
    const double progress = iss_swipe_progress_for_phase(phase, direction);

    // Velocity of gesture based on speed setting
    const double vel = isRight ? velocity : -velocity;

    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) {
        return false;
    }
    if (aim) CGEventSetLocation(ev, *aim);
    CGEventSetIntegerValueField(ev, kCGSEventTypeField, kCGSEventDockControl);
    CGEventSetIntegerValueField(ev, kCGEventGestureHIDType, kIOHIDEventTypeDockSwipe);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhase, phase);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeProgress, progress);
    CGEventSetIntegerValueField(ev, kCGEventGestureSwipeMotion, kCGGestureMotionHorizontal);

    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityX, vel);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityY, vel);
    CGEventPost(kCGSessionEventTap, ev);
    CFRelease(ev);
    return true;
}

// Swipes on the given display, or where the pointer is if that is NULL.
static bool iss_perform_switch_gesture(const char *displayID, ISSDirection direction, double velocity) {
    CGPoint point;
    bool needsAim;
    if (!aim_for_display(displayID, &point, &needsAim)) return false;
    const CGPoint *aim = needsAim ? &point : NULL;

    // Send three gesture events--began, changed, and ended
    // If we only send two then mission control doesn't work.
    lastOwnGestureAt = iss_monotonic_seconds();
    movedByOthers = false;
    return iss_post_dock_swipe(kCGSGesturePhaseBegan,   direction, velocity, aim)
        && iss_post_dock_swipe(kCGSGesturePhaseChanged, direction, velocity, aim)
        && iss_post_dock_swipe(kCGSGesturePhaseEnded,   direction, velocity, aim);
}

/** @brief Walks a CGWindowListCopyWindowInfo result
 *
 * Used for trying to determine if Exposé or Mission Control is active.
 *
 * @param windowList The window list to scan
 * @param outLayer18Count The count of layer-18 windows
 * @param outLayer20Count The count of layer-20 windows
 */
static void scan_dock_window_list(CFArrayRef windowList,
                                  int *outLayer18Count,
                                  int *outLayer20Count) {
    *outLayer18Count = 0;
    *outLayer20Count = 0;
    CFIndex count = CFArrayGetCount(windowList);
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef info = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        CFStringRef owner = (CFStringRef)CFDictionaryGetValue(info, CFSTR("kCGWindowOwnerName"));
        if (!owner || !CFEqual(owner, CFSTR("Dock"))) continue;
        int layer = 0;
        CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(info, CFSTR("kCGWindowLayer"));
        if (layerNum) {
            CFNumberGetValue(layerNum, kCFNumberIntType, &layer);
        }
        if (layer == 18) {
            (*outLayer18Count)++;
            continue;
        }
        if (layer == 20) {
            (*outLayer20Count)++;
        }
    }
}

// Testable helpers
bool iss_is_expose_detected_in_window_list(CFArrayRef windowList) {
    int layer18Count = 0;
    int layer20Count = 0;
    scan_dock_window_list(windowList, &layer18Count, &layer20Count);
    // App Exposé: layer-18 present, at least one layer-20, AND count(layer=20) <= count(layer=18)
    return layer18Count > 0 && layer20Count > 0 && layer20Count <= layer18Count;
}

bool iss_is_mission_control_detected_in_window_list(CFArrayRef windowList) {
    int layer18Count = 0;
    int layer20Count = 0;
    scan_dock_window_list(windowList, &layer18Count, &layer20Count);
    // Mission Control: layer-18 present AND count(layer=20) > count(layer=18)
    return layer18Count > 0 && layer20Count > layer18Count;
}

// Values are fixed for the unit tests, which cannot see this type.
typedef enum {
    ISSOverlayNone = 0,
    ISSOverlayMissionControl = 1,
    ISSOverlayAppExpose = 2,
} ISSOverlay;

// Testable helper: the overlay a WindowManager accessibility identifier stands
// for. Stage Manager lives in the same process, so anything else is ignored.
ISSOverlay iss_overlay_for_identifier(CFStringRef identifier) {
    if (CFStringHasPrefix(identifier, CFSTR("mc."))) return ISSOverlayMissionControl;
    if (CFStringHasPrefix(identifier, CFSTR("appexpose."))) return ISSOverlayAppExpose;
    return ISSOverlayNone;
}

// A system process and its accessibility element, looked up again if it restarts.
typedef struct {
    CFStringRef name;
    pid_t pid;
    AXUIElementRef element;
} ISSSystemProcess;

static ISSSystemProcess dockProcess = {CFSTR("Dock"), 0, NULL};
static ISSSystemProcess windowManagerProcess = {CFSTR("WindowManager"), 0, NULL};

static AXUIElementRef system_process_element(ISSSystemProcess *process) {
    if (process->element && (kill(process->pid, 0) == 0 || errno == EPERM)) {
        return process->element;
    }
    if (process->element) {
        CFRelease(process->element);
        process->element = NULL;
    }

    CFArrayRef windowList = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windowList) return NULL;
    for (CFIndex i = 0; i < CFArrayGetCount(windowList); i++) {
        CFDictionaryRef window = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        CFStringRef owner = (CFStringRef)CFDictionaryGetValue(window, kCGWindowOwnerName);
        CFNumberRef ownerPid = (CFNumberRef)CFDictionaryGetValue(window, kCGWindowOwnerPID);
        if (owner && ownerPid && CFEqual(owner, process->name)
            && CFNumberGetValue(ownerPid, kCFNumberIntType, &process->pid)) {
            process->element = AXUIElementCreateApplication(process->pid);
            break;
        }
    }
    CFRelease(windowList);
    return process->element;
}

/** @brief Asks macOS 27's WindowManager which overlay it is showing.
 *
 * Mission Control and App Exposé moved there from the Dock, so the window
 * layers counted above no longer match. WindowManager lists an accessibility
 * element for exactly as long as one of them is open.
 */
static ISSOverlay overlay_from_window_manager(void) {
    AXUIElementRef windowManager = system_process_element(&windowManagerProcess);
    CFTypeRef children = NULL;
    if (!windowManager
        || AXUIElementCopyAttributeValue(windowManager, kAXChildrenAttribute, &children) != kAXErrorSuccess
        || !children) {
        return ISSOverlayNone;
    }

    ISSOverlay overlay = ISSOverlayNone;
    if (CFGetTypeID(children) == CFArrayGetTypeID()) {
        CFArrayRef elements = (CFArrayRef)children;
        for (CFIndex i = 0; i < CFArrayGetCount(elements) && overlay == ISSOverlayNone; i++) {
            CFTypeRef identifier = NULL;
            AXUIElementRef element = (AXUIElementRef)CFArrayGetValueAtIndex(elements, i);
            if (AXUIElementCopyAttributeValue(element, kAXIdentifierAttribute, &identifier) != kAXErrorSuccess
                || !identifier) {
                continue;
            }
            if (CFGetTypeID(identifier) == CFStringGetTypeID()) {
                overlay = iss_overlay_for_identifier((CFStringRef)identifier);
            }
            CFRelease(identifier);
        }
    }
    CFRelease(children);
    return overlay;
}

/// Returns true when App Exposé is active. Before macOS 27 this counts window
/// layers, which is empirical and may not work in all cases.
bool iss_is_expose_active(void) {
    if (!overlayDetectionEnabled) return false;
    if (iss_requires_event_augmentation()) {
        return overlay_from_window_manager() == ISSOverlayAppExpose;
    }
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windowList) return false;
    bool result = iss_is_expose_detected_in_window_list(windowList);
    CFRelease(windowList);
    return result;
}

/// Returns true when Mission Control is active, with the same caveat.
bool iss_is_mission_control_active(void) {
    if (!overlayDetectionEnabled) return false;
    if (iss_requires_event_augmentation()) {
        return overlay_from_window_manager() == ISSOverlayMissionControl;
    }
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windowList) return false;
    bool result = iss_is_mission_control_detected_in_window_list(windowList);
    CFRelease(windowList);
    return result;
}

// Testable helper: the windows that exist for exactly as long as macOS 27's
// WindowManager is opening, showing or closing an overlay.
//
// The accessibility element goes away when the closing animation starts, but
// swipes are dropped until it ends, about half a second later. What lasts that
// long are the backdrop of Mission Control and App Exposé and Mission Control's
// bar of spaces. Other windows of an overlay close early.
//
// The list must include windows that are off screen. Opened from a full-screen
// Space, Mission Control closes in two steps: it first returns to that Space,
// which hides the backdrop with the desktop it is on, and only then finishes.
bool iss_overlay_windows_in_window_list(CFArrayRef windowList) {
    const int backdropLayer = 19;
    const int spacesBarLayer = 14;
    for (CFIndex i = 0; i < CFArrayGetCount(windowList); i++) {
        CFDictionaryRef window = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        CFStringRef owner = (CFStringRef)CFDictionaryGetValue(window, kCGWindowOwnerName);
        CFNumberRef layer = (CFNumberRef)CFDictionaryGetValue(window, kCGWindowLayer);
        int level = 0;
        if (owner && CFEqual(owner, CFSTR("WindowManager"))
            && layer && CFNumberGetValue(layer, kCFNumberIntType, &level)
            && (level == backdropLayer || level == spacesBarLayer)) {
            return true;
        }
    }
    return false;
}

bool iss_is_overlay_open(void) {
    if (iss_requires_event_augmentation()) {
        if (overlay_from_window_manager() != ISSOverlayNone) return true;
        CFArrayRef all = CGWindowListCopyWindowInfo(kCGWindowListOptionAll, kCGNullWindowID);
        if (!all) return false;
        bool result = iss_overlay_windows_in_window_list(all);
        CFRelease(all);
        return result;
    }
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windowList) return false;
    bool result = iss_is_expose_detected_in_window_list(windowList)
        || iss_is_mission_control_detected_in_window_list(windowList);
    CFRelease(windowList);
    return result;
}

// Window-server notifications for individual windows. Private, and only needed
// to learn when an overlay goes away, which nothing public announces.
static const uint32_t kCGSNotifyWindowClosed = 804;
typedef void (*CGSNotifyProc)(uint32_t type, void *data, size_t length, void *context, CGSConnectionID connection);
typedef CGError (*CGSRegisterConnectionNotifyProcFn)(CGSConnectionID, CGSNotifyProc, uint32_t, void *);
typedef CGError (*CGSRequestNotificationsForWindowsFn)(CGSConnectionID, const CGWindowID *, int);

typedef struct {
    void (*callback)(void *);
    void *context;
} OverlayListener;
static OverlayListener overlayListeners[4];
static double overlayClosedAt = 0.0;
static const int kOverlayListenerCount = sizeof(overlayListeners) / sizeof(overlayListeners[0]);

static bool request_overlay_window_notifications(void);
static void perform_deferred_switch(void *context);

static void overlay_window_closed(uint32_t type, void *data, size_t length,
                                  void *context, CGSConnectionID connection) {
    (void)type;
    (void)data;
    (void)length;
    (void)context;
    (void)connection;
    if (!overlayListeners[0].callback) return;
    // An overlay has several windows; the last one to go is the one that counts.
    // Some may have been added since the previous request.
    if (iss_is_overlay_open() && request_overlay_window_notifications()) return;
    overlayClosedAt = iss_monotonic_seconds();
    OverlayListener listeners[sizeof(overlayListeners) / sizeof(overlayListeners[0])];
    memcpy(listeners, overlayListeners, sizeof(listeners));
    memset(overlayListeners, 0, sizeof(overlayListeners));
    // What the user asked for goes first, so that a held follow sees it.
    for (int i = 0; i < kOverlayListenerCount; i++) {
        if (listeners[i].callback == perform_deferred_switch) listeners[i].callback(NULL);
    }
    for (int i = 0; i < kOverlayListenerCount && listeners[i].callback; i++) {
        if (listeners[i].callback != perform_deferred_switch) listeners[i].callback(listeners[i].context);
    }
}

// Asks for a notification when any window the overlay has now is closed.
static bool request_overlay_window_notifications(void) {
    static CGSRequestNotificationsForWindowsFn requestNotifications = NULL;
    static bool resolved = false;
    if (&CGSMainConnectionID == NULL) return false;
    if (!resolved) {
        resolved = true;
        CGSRegisterConnectionNotifyProcFn registerProc =
            (CGSRegisterConnectionNotifyProcFn)dlsym(RTLD_DEFAULT, "SLSRegisterConnectionNotifyProc");
        CGSRequestNotificationsForWindowsFn request =
            (CGSRequestNotificationsForWindowsFn)dlsym(RTLD_DEFAULT, "SLSRequestNotificationsForWindows");
        if (registerProc && request
            && registerProc(CGSMainConnectionID(), overlay_window_closed,
                            kCGSNotifyWindowClosed, NULL) == kCGErrorSuccess) {
            requestNotifications = request;
        }
    }
    if (!requestNotifications) return false;

    // The overlay's windows are WindowManager's from macOS 27, the Dock's before.
    // The Dock also has windows of its own, but those are off screen.
    bool windowManager = iss_requires_event_augmentation();
    ISSSystemProcess *process = windowManager ? &windowManagerProcess : &dockProcess;
    if (!system_process_element(process)) return false;
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        windowManager ? kCGWindowListOptionAll : kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windowList) return false;
    CGWindowID windows[64];
    const int capacity = sizeof(windows) / sizeof(windows[0]);
    int count = 0;
    for (CFIndex i = 0; i < CFArrayGetCount(windowList) && count < capacity; i++) {
        CFDictionaryRef window = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        CFNumberRef ownerPid = (CFNumberRef)CFDictionaryGetValue(window, kCGWindowOwnerPID);
        CFNumberRef layer = (CFNumberRef)CFDictionaryGetValue(window, kCGWindowLayer);
        CFNumberRef number = (CFNumberRef)CFDictionaryGetValue(window, kCGWindowNumber);
        int pid = 0, level = -1;
        if (ownerPid && layer && number
            && CFNumberGetValue(ownerPid, kCFNumberIntType, &pid) && pid == process->pid
            && CFNumberGetValue(layer, kCFNumberIntType, &level) && level >= 0
            && CFNumberGetValue(number, kCFNumberSInt32Type, &windows[count])) {
            count++;
        }
    }
    CFRelease(windowList);
    return count > 0
        && requestNotifications(CGSMainConnectionID(), windows, count) == kCGErrorSuccess;
}

bool iss_notify_when_overlay_closes(void (*callback)(void *context), void *context) {
    if (!request_overlay_window_notifications()) return false;
    for (int i = 0; i < kOverlayListenerCount; i++) {
        if (!overlayListeners[i].callback || overlayListeners[i].callback == callback) {
            overlayListeners[i] = (OverlayListener){callback, context};
            return true;
        }
    }
    return false;
}

void iss_sync_with_dock(void) {
    AXUIElementRef dock = system_process_element(&dockProcess);
    CFTypeRef role = NULL;
    if (dock && AXUIElementCopyAttributeValue(dock, kAXRoleAttribute, &role) == kAXErrorSuccess && role) {
        CFRelease(role);
    }
}

void iss_set_overlay_detection_enabled(bool enabled) {
    overlayDetectionEnabled = enabled;
}

bool iss_init(void) {
    if (globalTap) {
        return true;
    }

    // Accessibility calls block until the other process answers, and ours run on
    // the main thread. A responsive one takes milliseconds; do not wait longer
    // than this for a frozen one. Set on the system-wide element it applies to all.
    AXUIElementRef systemWide = AXUIElementCreateSystemWide();
    if (systemWide) {
        AXUIElementSetMessagingTimeout(systemWide, 0.25f);
        CFRelease(systemWide);
    }

    if (!predictionsDict) {
        predictionsDict = CFDictionaryCreateMutable(NULL, 0, &kCFCopyStringDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }

    // Creating a gesture-only tap is not guaranteed to fail without the
    // permission the way a keyboard one does, so ask outright.
    if (!AXIsProcessTrusted()) {
        return false;
    }

    CGEventMask mask = (1ULL << kCGSEventGesture) | (1ULL << kCGSEventDockControl);
    globalTap = CGEventTapCreate(
        kCGSessionEventTap,
        kCGHeadInsertEventTap,
        kCGEventTapOptionDefault,
        mask,
        eventTapCallback,
        NULL
    );

    if (!globalTap) {
        return false;
    }

    globalSource = CFMachPortCreateRunLoopSource(NULL, globalTap, 0);
    if (!globalSource) {
        CFRelease(globalTap);
        globalTap = NULL;
        return false;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), globalSource, kCFRunLoopCommonModes);
    CGEventTapEnable(globalTap, true);

    naturalScrolling = -1;
    CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(),
                                    &naturalScrolling, natural_scrolling_changed,
                                    CFSTR("SwipeScrollDirectionDidChangeNotification"),
                                    NULL, CFNotificationSuspensionBehaviorDeliverImmediately);

    return true;
}

void iss_destroy(void) {
    syntheticEventsToPassThrough = 0;
    if (predictionsDict) {
        CFRelease(predictionsDict);
        predictionsDict = NULL;
    }
    if (globalTap) {
        CFNotificationCenterRemoveObserver(CFNotificationCenterGetDistributedCenter(),
                                           &naturalScrolling,
                                           CFSTR("SwipeScrollDirectionDidChangeNotification"),
                                           NULL);
        CGEventTapEnable(globalTap, false);
        if (globalSource) {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), globalSource, kCFRunLoopCommonModes);
            CFRelease(globalSource);
            globalSource = NULL;
        }
        CFRelease(globalTap);
        globalTap = NULL;
    }
}

bool iss_get_space_info(ISSSpaceInfo *info) {
    if (!info) {
        return false;
    }

    memset(info, 0, sizeof(*info));
    return load_space_info_for_display(info, true);
}

bool iss_get_menubar_space_info(ISSSpaceInfo *info) {
    if (!info) {
        return false;
    }

    memset(info, 0, sizeof(*info));
    return load_space_info_for_display(info, false);
}

unsigned long iss_user_switch_count(void) {
    return userSwitchCount;
}

// What the user asked for while an overlay was closing.
static struct {
    bool active;
    char displayID[128];
    bool hasTarget;
    unsigned int target;
    int steps; // relative to the target, or else to where the overlay leaves us
    bool fromSwipe;
} deferredSwitch;

// Swipes were seen 0.3 to 0.45 s apart when nothing seemed to happen, so the
// second is often made just after the first has taken effect.
static const double kRepeatedSwipeWindow = 0.4;
static double deferredSwipeDoneAt = 0.0;

bool iss_switch(ISSDirection direction) {
    userSwitchCount++;
    ISSSpaceInfo info;
    if (!iss_get_space_info(&info)) {
        return iss_perform_switch_gesture(NULL, direction, gestureSpeed);
    }
    const int step = direction == ISSDirectionLeft ? -1 : 1;
    // Nothing moves until the overlay is gone, so people swipe again. Those swipes
    // mean one switch: only the last counts. Shortcuts still add up.
    if (swipeTracking) {
        const bool repeated = deferredSwitch.steps * step > 0
            && iss_monotonic_seconds() - deferredSwipeDoneAt < kRepeatedSwipeWindow;
        if (repeated) return true;
        deferredSwitch.steps = 0;
    }
    deferredSwitch.fromSwipe = swipeTracking;
    if (switch_after_overlay_closes(info.displayID, NULL, step)) return true;
    if (iss_should_block_switch(&info, direction)) return false;

    unsigned int index;
    effective_current_space(&info, &index);
    return send_switch(&info, index + (unsigned int)step, 0);
}

// Switch to targetIndex using an already-loaded snapshot, so callers can use
// one consistent view of the display for both lookup and switch.
static bool iss_switch_to_index_with_info(const ISSSpaceInfo *info, unsigned int targetIndex) {
    assert(info->spaceCount > 0);

    bool outOfBounds = targetIndex >= info->spaceCount;
    if (outOfBounds) {
        targetIndex = info->spaceCount - 1;
    }
    return send_switch(info, targetIndex, 0) && !outOfBounds;
}

bool iss_switch_to_index(unsigned int targetIndex) {
    userSwitchCount++;
    ISSSpaceInfo info;
    if (!iss_get_space_info(&info)) {
        return false;
    }
    if (targetIndex < info.spaceCount
        && switch_after_overlay_closes(info.displayID, &targetIndex, 0)) {
        return true;
    }
    return iss_switch_to_index_with_info(&info, targetIndex);
}

// MARK: - Making sure a switch happens

// macOS drops swipes without a word while Mission Control or App Exposé is
// closing, and for some 10 ms after. So a switch asked for in that time waits
// until the overlay is gone, and every switch is checked for having happened.

// Where our latest switch on a display is meant to end up, until it has.
typedef struct {
    char displayID[128];
    CGSSpaceID from;
    CGSSpaceID goal; // 0 once it is reached or given up
    int attempts;
    unsigned int generation;
} ExpectedSwitch;
static ExpectedSwitch expectedSwitches[ISS_MAX_DISPLAYS];
static const int kMaxSwitchAttempts = 3;

// Testable helper: how far a switch has come, by the indices of its spaces.
ISSSwitchProgress iss_switch_progress(unsigned int from, unsigned int goal, unsigned int current) {
    if (current == goal) return ISSSwitchArrived;
    if (current == from) return ISSSwitchNotStarted;
    bool between = from < goal ? current > from && current < goal : current < from && current > goal;
    return between ? ISSSwitchOnItsWay : ISSSwitchElsewhere;
}

// Testable helper: where a deferred switch goes. It stops at the last space.
unsigned int iss_deferred_target(const unsigned int *target, int steps, unsigned int current,
                                 unsigned int spaceCount) {
    long index = (long)(target ? *target : current) + steps;
    if (index < 0) return 0;
    return index >= (long)spaceCount ? spaceCount - 1 : (unsigned int)index;
}

static bool space_info_for_id(const char *displayID, ISSSpaceInfo *outInfo) {
    ISSSpaceInfo displays[ISS_MAX_DISPLAYS];
    unsigned int count = iss_get_all_space_info(displays, ISS_MAX_DISPLAYS);
    for (unsigned int i = 0; i < count; i++) {
        if (strcmp(displays[i].displayID, displayID) == 0) {
            *outInfo = displays[i];
            return true;
        }
    }
    return false;
}

static void check_expected_switch(ExpectedSwitch *expected);

static void expect_switch(const ISSSpaceInfo *info, unsigned int targetIndex, int attempts) {
    if (info->currentIndex >= ISS_MAX_SPACES || targetIndex >= ISS_MAX_SPACES) return;
    ExpectedSwitch *slot = NULL;
    for (int i = 0; i < ISS_MAX_DISPLAYS && !slot; i++) {
        if (strcmp(expectedSwitches[i].displayID, info->displayID) == 0) slot = &expectedSwitches[i];
    }
    for (int i = 0; i < ISS_MAX_DISPLAYS && !slot; i++) {
        if (expectedSwitches[i].goal == 0) slot = &expectedSwitches[i];
    }
    if (!slot) return;
    strlcpy(slot->displayID, info->displayID, sizeof(slot->displayID));
    slot->from = info->spaceIds[info->currentIndex];
    slot->goal = info->spaceIds[targetIndex];
    slot->attempts = attempts;
    const unsigned int generation = ++slot->generation;

    // An instant switch takes some 30 ms per space, an animated one most of a
    // second. Right after an overlay a dropped one is likely, so look sooner.
    // Each attempt waits longer: macOS once took 1.3 s to recover.
    const bool afterOverlay = iss_monotonic_seconds() - overlayClosedAt < 0.05;
    const double patience =
        (gestureSpeed < kModernAnimatedFlingLimit ? 1.5 : afterOverlay ? 0.1 : 0.25) * (1 << attempts);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(patience * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        if (slot->generation == generation && slot->goal != 0) check_expected_switch(slot);
    });
}

static bool send_switch(const ISSSpaceInfo *info, unsigned int targetIndex, int attempts) {
    unsigned int index;
    effective_current_space(info, &index);
    if (index == targetIndex) return true;

    ISSDirection direction = index < targetIndex ? ISSDirectionRight : ISSDirectionLeft;
    unsigned int steps = direction == ISSDirectionRight ? targetIndex - index : index - targetIndex;
    // Multiply velocity by number of steps for faster multi-space switching
    double velocity = gestureSpeed * steps;
    for (unsigned int i = 0; i < steps; i++) {
        if (!iss_perform_switch_gesture(info->displayID, direction, velocity)) {
            return false;
        }
    }

    set_prediction(info->displayID, targetIndex);
    expect_switch(info, targetIndex, attempts);
    if (attempts == 0 && switchCallback) { switchCallback(targetIndex, info->displayID); }
    return true;
}

static void check_expected_switch(ExpectedSwitch *expected) {
    const CGSSpaceID goal = expected->goal;
    expected->goal = 0;
    // The Dock does not answer while it is switching.
    iss_sync_with_dock();

    ISSSpaceInfo info;
    unsigned int from, target;
    if (movedByOthers
        || !space_info_for_id(expected->displayID, &info)
        || !iss_space_index_for_id(info.spaceIds, info.spaceCount, goal, &target)
        || !iss_space_index_for_id(info.spaceIds, info.spaceCount, expected->from, &from)) {
        return;
    }
    switch (iss_switch_progress(from, target, info.currentIndex)) {
    case ISSSwitchArrived:
    case ISSSwitchElsewhere:
        return;
    case ISSSwitchOnItsWay:
        expect_switch(&info, target, expected->attempts);
        return;
    case ISSSwitchNotStarted:
        break;
    }

    iss_forget_pending_switches();
    if (iss_is_overlay_open()) {
        (void)switch_after_overlay_closes(info.displayID, NULL, (int)target - (int)info.currentIndex);
    } else if (expected->attempts < kMaxSwitchAttempts) {
        (void)send_switch(&info, target, expected->attempts + 1);
    }
}

// An overlay that is closing still has its windows, but no longer an
// accessibility element. While it is open, swipes do work.
static bool is_overlay_closing(void) {
    if (!iss_requires_event_augmentation()) return false;
    CFArrayRef all = CGWindowListCopyWindowInfo(kCGWindowListOptionAll, kCGNullWindowID);
    if (!all) return false;
    bool hasWindows = iss_overlay_windows_in_window_list(all);
    CFRelease(all);
    return hasWindows && overlay_from_window_manager() == ISSOverlayNone;
}

static void perform_deferred_switch(void *context) {
    (void)context;
    if (!deferredSwitch.active) return;
    deferredSwitch.active = false;
    if (deferredSwitch.fromSwipe) deferredSwipeDoneAt = iss_monotonic_seconds();
    // Whatever was activated by the closing itself is not to be followed.
    userSwitchCount++;
    iss_forget_pending_switches();
    ISSSpaceInfo info;
    if (space_info_for_id(deferredSwitch.displayID, &info)) {
        unsigned int target = iss_deferred_target(
            deferredSwitch.hasTarget ? &deferredSwitch.target : NULL,
            deferredSwitch.steps, info.currentIndex, info.spaceCount);
        (void)send_switch(&info, target, 0);
    }
}

// Opened from a full-screen space, Mission Control shows the desktop until it
// has closed. So a relative switch is counted from the space it leaves us on.
static bool switch_after_overlay_closes(const char *displayID, const unsigned int *target, int steps) {
    if (!is_overlay_closing()
        || !iss_notify_when_overlay_closes(perform_deferred_switch, NULL)) {
        return false;
    }
    if (!deferredSwitch.active || target || strcmp(deferredSwitch.displayID, displayID) != 0) {
        deferredSwitch.active = true;
        strlcpy(deferredSwitch.displayID, displayID, sizeof(deferredSwitch.displayID));
        deferredSwitch.hasTarget = target != NULL;
        deferredSwitch.target = target ? *target : 0;
        deferredSwitch.steps = 0;
    }
    deferredSwitch.steps += steps;
    return true;
}

// Mask for CGSCopySpacesForWindows: current | other | user space types.
static const int kISSSpacesMaskAll = 7;

/** @brief Collects a process's normal-level windows.
 *
 * Pure helper (exposed non-static for tests). Preserves window-list order,
 * which CGWindowListCopyWindowInfo reports roughly front-to-back. Returns
 * the window dictionaries themselves: callers need both kCGWindowNumber and
 * kCGWindowIsOnscreen.
 *
 * @param windowList A CGWindowListCopyWindowInfo-style array of dictionaries.
 * @param pid Owner process to filter on.
 * @return A new array of the matching window dictionaries, or NULL if none.
 */
CFMutableArrayRef iss_copy_layer0_windows_for_pid(CFArrayRef windowList, pid_t pid) {
    if (!windowList) {
        return NULL;
    }

    CFMutableArrayRef windows = NULL;
    CFIndex count = CFArrayGetCount(windowList);
    for (CFIndex i = 0; i < count; i++) {
        const void *value = CFArrayGetValueAtIndex(windowList, i);
        if (!value || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
            continue;
        }
        CFDictionaryRef window = (CFDictionaryRef)value;

        CFNumberRef ownerPid = (CFNumberRef)CFDictionaryGetValue(window, kCGWindowOwnerPID);
        int owner = -1;
        if (!ownerPid || CFGetTypeID(ownerPid) != CFNumberGetTypeID()
            || !CFNumberGetValue(ownerPid, kCFNumberIntType, &owner) || owner != (int)pid) {
            continue;
        }

        CFNumberRef layerNumber = (CFNumberRef)CFDictionaryGetValue(window, kCGWindowLayer);
        int layer = -1;
        if (!layerNumber || CFGetTypeID(layerNumber) != CFNumberGetTypeID()
            || !CFNumberGetValue(layerNumber, kCFNumberIntType, &layer) || layer != 0) {
            continue;
        }

        CFNumberRef windowNumber = (CFNumberRef)CFDictionaryGetValue(window, kCGWindowNumber);
        if (!windowNumber || CFGetTypeID(windowNumber) != CFNumberGetTypeID()) {
            continue;
        }

        if (!windows) {
            windows = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
            if (!windows) {
                return NULL;
            }
        }
        CFArrayAppendValue(windows, window);
    }

    return windows;
}

/** @brief Maps a CGS space id to its index within a snapshot's id table.
 *
 * Pure helper (exposed non-static for tests).
 *
 * @param spaceIds Snapshot id table (zero entries are unrecorded slots).
 * @param spaceCount True space count; scan is bounded by ISS_MAX_SPACES.
 * @param spaceId Space id to look up (0 never matches).
 * @param outIndex Receives the matching index.
 * @return true if found.
 */
bool iss_space_index_for_id(const uint64_t *spaceIds, unsigned int spaceCount,
                            uint64_t spaceId, unsigned int *outIndex) {
    if (!spaceIds || !outIndex || spaceId == 0) {
        return false;
    }
    unsigned int limit = spaceCount < ISS_MAX_SPACES ? spaceCount : ISS_MAX_SPACES;
    for (unsigned int i = 0; i < limit; i++) {
        if (spaceIds[i] == spaceId) {
            *outIndex = i;
            return true;
        }
    }
    return false;
}

// The space a display shows once our own switches on it are done. During rapid
// bursts the snapshot lags behind them, while the prediction does not.
static uint64_t effective_current_space(const ISSSpaceInfo *info, unsigned int *outIndex) {
    unsigned int index;
    if (!get_prediction(info->displayID, &index) || index >= info->spaceCount) {
        index = info->currentIndex;
    }
    *outIndex = index;
    return index < ISS_MAX_SPACES ? info->spaceIds[index] : 0;
}

/** @brief Finds the display and index of the first of a window's spaces.
 *
 * @param currentCounts Whether a current space qualifies. If so it wins over
 *                      any other, so that nothing moves for what is in view.
 */
static bool find_space_of_window(CGWindowID windowId, const ISSSpaceInfo *displays,
                                 unsigned int displayCount, bool currentCounts,
                                 unsigned int *outDisplay, unsigned int *outIndex, bool *outIsCurrent) {
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &windowId);
    if (!number) return false;
    CFArrayRef oneWindow = CFArrayCreate(NULL, (const void **)&number, 1, &kCFTypeArrayCallBacks);
    CFRelease(number);
    if (!oneWindow) return false;
    // Queried per window: a batched call returns an unattributed union of
    // spaces, losing which window lives where.
    CFArrayRef spaces = CGSCopySpacesForWindows(CGSMainConnectionID(), kISSSpacesMaskAll, oneWindow);
    CFRelease(oneWindow);
    if (!spaces) return false;

    bool found = false;
    *outIsCurrent = false;
    for (CFIndex j = 0; j < CFArrayGetCount(spaces) && !*outIsCurrent; j++) {
        CFNumberRef idNumber = (CFNumberRef)CFArrayGetValueAtIndex(spaces, j);
        int64_t rawId = 0;
        if (!idNumber || CFGetTypeID(idNumber) != CFNumberGetTypeID()
            || !CFNumberGetValue(idNumber, kCFNumberSInt64Type, &rawId) || rawId == 0) {
            continue;
        }
        for (unsigned int d = 0; d < displayCount; d++) {
            unsigned int index, current;
            if (!iss_space_index_for_id(displays[d].spaceIds, displays[d].spaceCount, (uint64_t)rawId, &index)) {
                continue;
            }
            const bool isCurrent = effective_current_space(&displays[d], &current) == (uint64_t)rawId;
            if (isCurrent && !currentCounts) break;
            if (isCurrent || !found) {
                *outDisplay = d;
                *outIndex = index;
                *outIsCurrent = isCurrent;
                found = true;
            }
            break;
        }
    }
    CFRelease(spaces);
    return found;
}

static bool window_lookup_available(void) {
    // Local availability check only -- cgs_symbols_available() gates every
    // existing switch path and must not grow this feature's dependency.
    return &CGSCopySpacesForWindows != NULL && cgs_symbols_available() && CGSMainConnectionID() != 0;
}

static bool find_space_of_app(pid_t pid, const ISSSpaceInfo *displays, unsigned int displayCount,
                              unsigned int *outDisplay, unsigned int *outIndex) {
    if (!window_lookup_available()) return false;
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionAll | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!windowList) return false;
    CFMutableArrayRef windows = iss_copy_layer0_windows_for_pid(windowList, pid);
    CFRelease(windowList);
    if (!windows) return false;

    bool found = false;
    bool isCurrent = false;
    for (CFIndex i = 0; i < CFArrayGetCount(windows) && !isCurrent; i++) {
        CFDictionaryRef window = (CFDictionaryRef)CFArrayGetValueAtIndex(windows, i);
        CGWindowID windowId = 0;
        CFNumberGetValue((CFNumberRef)CFDictionaryGetValue(window, kCGWindowNumber),
                         kCFNumberSInt32Type, &windowId);
        // Only a *visible* window makes the app reachable on a current space.
        // Apps park invisible utility windows on the desktop space (Chrome
        // keeps a small offscreen one), and a hidden or minimized window will
        // not be revealed by activation either -- none of those should
        // suppress the switch to where the app's real windows live.
        const bool onscreen =
            CFDictionaryGetValue(window, kCGWindowIsOnscreen) == kCFBooleanTrue;
        unsigned int display, index;
        if (find_space_of_window(windowId, displays, displayCount, onscreen, &display, &index, &isCurrent)
            && (isCurrent || !found)) {
            *outDisplay = display;
            *outIndex = index;
            found = true;
        }
    }
    CFRelease(windows);
    return found;
}

bool iss_get_space_index_for_app(pid_t pid, const ISSSpaceInfo *info, unsigned int *outIndex) {
    unsigned int display;
    return info && outIndex && info->spaceCount > 0
        && find_space_of_app(pid, info, 1, &display, outIndex);
}

bool iss_window_id_for_ax_element(const void *element, uint32_t *outWindowId) {
    if (!element || !outWindowId || &_AXUIElementGetWindow == NULL) {
        return false;
    }
    // The app announces a new window before it is on any space. It answers this
    // only once it is done with that, so afterwards the window has its place.
    CFTypeRef role = NULL;
    if (AXUIElementCopyAttributeValue((AXUIElementRef)element, kAXRoleAttribute, &role) == kAXErrorSuccess && role) {
        CFRelease(role);
    }

    CGWindowID windowId = 0;
    if (_AXUIElementGetWindow((AXUIElementRef)element, &windowId) != kAXErrorSuccess || windowId == 0) {
        return false;
    }
    *outWindowId = windowId;
    return true;
}

// Testable helper: whether a space from CGSCopyManagedDisplaySpaces belongs to a
// full-screen app that has quit. Such a space stays current while it closes, and
// all that time its entry lacks the process id it otherwise has.
bool iss_space_is_closing(CFDictionaryRef space) {
    CFNumberRef type = (CFNumberRef)CFDictionaryGetValue(space, CFSTR("type"));
    int value = 0;
    return type && CFGetTypeID(type) == CFNumberGetTypeID()
        && CFNumberGetValue(type, kCFNumberIntType, &value)
        && value == kCGSSpaceTypeFullScreen
        && !CFDictionaryContainsKey(space, CFSTR("pid"));
}

bool iss_is_full_screen_space_closing(void) {
    if (!cgs_symbols_available()) return false;
    CFArrayRef displays = CGSCopyManagedDisplaySpaces(CGSMainConnectionID(), NULL);
    if (!displays) return false;

    bool closing = false;
    for (CFIndex i = 0; i < CFArrayGetCount(displays) && !closing; i++) {
        CFTypeRef display = CFArrayGetValueAtIndex(displays, i);
        if (!display || CFGetTypeID(display) != CFDictionaryGetTypeID()) continue;
        CFTypeRef space = CFDictionaryGetValue((CFDictionaryRef)display, CFSTR("Current Space"));
        closing = space && CFGetTypeID(space) == CFDictionaryGetTypeID()
            && iss_space_is_closing((CFDictionaryRef)space);
    }
    CFRelease(displays);
    return closing;
}

bool iss_is_switch_pending(void) {
    ISSSpaceInfo displays[ISS_MAX_DISPLAYS];
    unsigned int count = iss_get_all_space_info(displays, ISS_MAX_DISPLAYS);
    for (unsigned int i = 0; i < count; i++) {
        unsigned int predicted;
        if (get_prediction(displays[i].displayID, &predicted) && predicted != displays[i].currentIndex) {
            return true;
        }
        for (int k = 0; k < ISS_MAX_DISPLAYS && !movedByOthers; k++) {
            if (expectedSwitches[k].goal != 0
                && strcmp(expectedSwitches[k].displayID, displays[i].displayID) == 0
                && expectedSwitches[k].goal != displays[i].spaceIds[displays[i].currentIndex]) {
                return true;
            }
        }
    }
    return false;
}

bool iss_switch_to_window(uint32_t windowId) {
    ISSSpaceInfo displays[ISS_MAX_DISPLAYS];
    unsigned int count = iss_get_all_space_info(displays, ISS_MAX_DISPLAYS);
    unsigned int display, index;
    bool isCurrent;
    // No visibility filter here: the window is being focused, which is proof
    // enough. A window on all spaces is reachable right here.
    return windowId != 0 && window_lookup_available()
        && find_space_of_window(windowId, displays, count, true, &display, &index, &isCurrent)
        && iss_switch_to_index_with_info(&displays[display], index);
}

bool iss_switch_to_app(pid_t pid) {
    ISSSpaceInfo displays[ISS_MAX_DISPLAYS];
    unsigned int count = iss_get_all_space_info(displays, ISS_MAX_DISPLAYS);
    unsigned int display, index;
    // Same snapshot for lookup and switch; the current==target check inside
    // provides the no-op path.
    return find_space_of_app(pid, displays, count, &display, &index)
        && iss_switch_to_index_with_info(&displays[display], index);
}

void iss_set_swipe_override(bool enabled) {
    swipeOverrideEnabled = enabled;
    if (!enabled) {
        swipeTracking = false;
        swipeFired = false;
    }
}

void iss_set_gesture_speed(double speed) {
    gestureSpeed = speed;
}

void iss_forget_pending_switches(void) {
    if (predictionsDict) {
        CFDictionaryRemoveAllValues(predictionsDict);
    }
}

void iss_reset_predictions(void) {
    // Space-change notifications fire for every intermediate hop of our own
    // gestures; ignore them until the burst has settled -- unless someone else
    // has gestured since, in which case the prediction is what is wrong.
    if (gestures_in_flight() && !movedByOthers) return;
    iss_forget_pending_switches();
}

void iss_set_switch_callback(ISSSwitchCallback callback) {
    switchCallback = callback;
}
