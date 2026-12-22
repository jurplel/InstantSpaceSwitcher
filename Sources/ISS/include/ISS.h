#ifndef _ISS_H
#define _ISS_H

#include <stdbool.h>
#include <sys/types.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>

/** Maximum number of per-display space ids retained in ISSSpaceInfo. The true
 * space count is not capped; only the id array is. */
#define ISS_MAX_SPACES 64

/** Maximum number of displays looked at. */
#define ISS_MAX_DISPLAYS 16

/** How far a switch has come. */
typedef enum {
    ISSSwitchNotStarted,
    ISSSwitchOnItsWay,
    ISSSwitchArrived,
    ISSSwitchElsewhere, /**< On a space that is not on the way: someone else moved */
} ISSSwitchProgress;

/** @brief Initialize resources
 * @return true on success, false on failure
 */
bool iss_init(void);

/** @brief Clean up resources */
void iss_destroy(void);

/** @brief The direction to switch spaces towards */
typedef enum {
    ISSDirectionLeft = 0,
    ISSDirectionRight = 1
} ISSDirection;

/**
 * @brief Describes the current space state for the active display.
 */
typedef struct {
    unsigned int currentIndex; /**< Zero-based index of the active space */
    unsigned int spaceCount;   /**< Total number of user-visible spaces */
    char displayID[128];       /**< UUID string of the display */
    /** CGS space id (id64) for each index, in switching order. Entries beyond
     * ISS_MAX_SPACES are not recorded; spaceCount stays the true count. */
    uint64_t spaceIds[ISS_MAX_SPACES];
} ISSSpaceInfo;

/**
 * @brief Performs the space switch if the requested move is within bounds.
 * @param direction The direction to switch spaces towards
 * @return true if the switch was posted, false if blocked by bounds or errors
 */
bool iss_switch(ISSDirection direction);

/**
 * @brief Retrieves the current space info for the display where the cursor is located.
 * @param info Output pointer that receives the info struct.
 * @return true on success, false if unavailable (e.g. API failure)
 */
bool iss_get_space_info(ISSSpaceInfo *info);

/**
 * @brief Retrieves the current space info for the active menu-bar display.
 * @param info Output pointer that receives the info struct.
 * @return true on success, false if unavailable (e.g. API failure)
 */
bool iss_get_menubar_space_info(ISSSpaceInfo *info);

/**
 * @brief Retrieves the space info of every display.
 * @return The number of entries written.
 */
unsigned int iss_get_all_space_info(ISSSpaceInfo *infos, unsigned int capacity);

/**
 * @brief The display an ISSSpaceInfo's displayID stands for.
 * @return kCGNullDirectDisplay if it is unknown, or stands for all displays.
 */
CGDirectDisplayID iss_display_for_id(const char *displayID);

/**
 * @brief How many times the user has switched space, by shortcut or by swipe.
 *
 * Compare two readings to learn whether they did in between.
 */
unsigned long iss_user_switch_count(void);

/**
 * @brief Determines if a move in the given direction is allowed for the info.
 * @param info Space info snapshot.
 * @param direction Desired direction to move.
 * @return true if the move is permissible.
 */
bool iss_can_move(ISSSpaceInfo info, ISSDirection direction);

/**
 * @brief Attempts to switch directly to the provided space index.
 * @param targetIndex Zero-based index for the desired space.
 * @return true if the request succeeded (already on target or switches posted)
 */
bool iss_switch_to_index(unsigned int targetIndex);

/**
 * @brief Resolves the space index an application activation should land on.
 *
 * Scans the app's normal-level windows (front-to-back) and asks CGS which
 * spaces contain them. If any window is already on the current space (or on
 * an all-spaces/sticky window's space set that includes it), the current
 * index is reported so callers can no-op. Otherwise the first window whose
 * space maps into the snapshot wins.
 *
 * @param pid Process id of the activated application.
 * @param info Space snapshot to resolve against (also used for switching, so
 *             lookup and switch share one consistent display view).
 * @param outIndex Receives the zero-based target index.
 * @return true if an index was resolved; false if the app has no windows on
 *         any known space of this display, or the CGS API is unavailable.
 */
bool iss_get_space_index_for_app(pid_t pid, const ISSSpaceInfo *info, unsigned int *outIndex);

/**
 * @brief Resolves the CG window id behind an accessibility (AX) window element.
 *
 * Wraps the private _AXUIElementGetWindow so all private-symbol handling
 * stays in this library, weak-linked and availability-checked.
 *
 * @param element An AXUIElement of role AXWindow.
 * @param outWindowId Receives the CGWindowID.
 * @return true on success; false if the symbol or the window id is unavailable.
 */
bool iss_window_id_for_ax_element(const void *element, uint32_t *outWindowId);

/**
 * @brief Instantly switches to the space a specific window lives on.
 *
 * The window-level companion of iss_switch_to_app, intended for following
 * focus changes (an app ordering a window front without an activation edge,
 * or focus moving between one app's windows on different spaces). Works on
 * whichever display the window is, without moving the pointer.
 *
 * @param windowId CG window id.
 * @return true if already on the window's space or switches were posted.
 */
bool iss_switch_to_window(uint32_t windowId);

/**
 * @brief Returns true while macOS is removing the full-screen space of an app.
 *
 * When a full-screen app quits, its space stays current for roughly a quarter
 * of a second with nothing on it, and macOS then moves to a neighbour by
 * itself. A switch posted in between is computed from a layout that is about to
 * change and collides with that move.
 *
 * @return true if that is happening on any display.
 */
bool iss_is_full_screen_space_closing(void);

/**
 * @brief Instantly switches to the space of an application's windows.
 *
 * Intended for following app activation (e.g. Cmd-Tab with the Dock's
 * workspaces-auto-swoosh disabled). No-ops (returning true) when the app is
 * already in view on some display. Otherwise switches the display its
 * frontmost window is on, without moving the pointer.
 *
 * @param pid Process id of the activated application.
 * @return true if already on a suitable space or switches were posted.
 */
bool iss_switch_to_app(pid_t pid);

/**
 * @brief Enables or disables interception of trackpad horizontal swipe gestures.
 *
 * When enabled, native horizontal dock-swipe gestures are suppressed and
 * replaced with instant space switches (no sliding animation).
 * @param enabled true to intercept, false to pass gestures through normally.
 */
void iss_set_swipe_override(bool enabled);

/**
 * @brief Callback invoked after any successful space switch.
 * @param newSpaceIndex Zero-based index of the space that was switched to.
 * @param displayID The display it is on, valid during the call.
 */
typedef void (*ISSSwitchCallback)(unsigned int newSpaceIndex, const char *displayID);

/**
 * @brief Registers a callback invoked after each successful space switch.
 * @param callback Function pointer, or NULL to clear.
 */
void iss_set_switch_callback(ISSSwitchCallback callback);

/**
 * @brief Resets the predicted space indices so the next bounds check falls back
 * to live CGS data. Call this whenever the active space changes externally
 * (e.g. from activeSpaceDidChangeNotification).
 */
void iss_reset_predictions(void);

// MARK: - Public API

/**
 * @brief Waits until the Dock has finished what it is doing right now.
 *
 * When the Dock changes space it activates an app there first and tells the
 * window server about the new space a few milliseconds later, both within one
 * turn of its main thread. In between, asking for the current space gives the
 * old answer. The Dock only replies to this once that turn is over, so
 * afterwards the answer is right.
 */
void iss_sync_with_dock(void);

/**
 * @brief Returns true while one of our own switches is posted but not yet done.
 */
bool iss_is_switch_pending(void);

/** @brief Gives up on our own switches that have not happened, so that the
 * current space counts again. */
void iss_forget_pending_switches(void);

/**
 * @brief Returns true while Mission Control or App Exposé is open or closing.
 *
 * macOS drops swipes until the closing animation is over.
 * Unlike the iss_is_..._active() pair this ignores the overlay detection setting.
 */
bool iss_is_overlay_open(void);

/**
 * @brief Calls back once, on the main thread, when the open overlay has closed.
 *
 * @return false if there is no overlay or macOS cannot tell us; the callback is
 *         not called then.
 */
bool iss_notify_when_overlay_closes(void (*callback)(void *context), void *context);

/**
 * @brief Returns true when App Exposé is currently active.
 * Detects a Dock layer-18 overlay combined with 1-2 layer-20 windows.
 */
bool iss_is_expose_active(void);

/**
 * @brief Returns true when Mission Control is currently active.
 * Detects a Dock layer-18 overlay combined with 3+ layer-20 windows.
 */
bool iss_is_mission_control_active(void);

/**
 * @brief Enables or disables experimental overlay detection.
 * When disabled, iss_is_expose_active() and iss_is_mission_control_active() always return false.
 * @param enabled true to enable detection, false to disable.
 */
void iss_set_overlay_detection_enabled(bool enabled);

/**
 * @brief Sets the gesture speed for swipe override
 * @param speed The velocity value for the gesture
 */
void iss_set_gesture_speed(double speed);

#endif /* _ISS_H */
