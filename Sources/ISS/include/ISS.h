#ifndef _ISS_H
#define _ISS_H

#include <stdbool.h>
#include <sys/types.h>
#include <CoreFoundation/CoreFoundation.h>

/** Maximum number of per-display space ids retained in ISSSpaceInfo. The true
 * space count is not capped; only the id array is. */
#define ISS_MAX_SPACES 64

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
 * @brief Resolves the space index a specific window lives on.
 *
 * Unlike the app-level lookup there is no visibility filtering: callers pass
 * a window that is being focused, which is window-level truth by itself.
 * Sticky/all-spaces windows resolve to the current index (no-op for callers).
 *
 * @param windowId CG window id.
 * @param info Space snapshot to resolve against.
 * @param outIndex Receives the zero-based index.
 * @return true if resolved; false when the window is on no known space of
 *         this display or the CGS API is unavailable.
 */
bool iss_get_space_index_for_window(uint32_t windowId, const ISSSpaceInfo *info, unsigned int *outIndex);

/**
 * @brief Instantly switches to the space a specific window lives on.
 *
 * The window-level companion of iss_switch_to_app, intended for following
 * focus changes (an app ordering a window front without an activation edge,
 * or focus moving between one app's windows on different spaces).
 *
 * @param windowId CG window id.
 * @return true if already on the window's space or switches were posted.
 */
bool iss_switch_to_window(uint32_t windowId);

/**
 * @brief Instantly switches to the space of an application's windows.
 *
 * Intended for following app activation (e.g. Cmd-Tab with the Dock's
 * workspaces-auto-swoosh disabled). No-ops (returning true) when the app is
 * already reachable on the current space.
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
 */
typedef void (*ISSSwitchCallback)(unsigned int newSpaceIndex);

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
 * @brief Returns true when a keystroke is the most recent expression of intent.
 *
 * A keystroke is unambiguous user intent, unlike an app activation, which
 * macOS also emits as a side effect of its own space changes. Callers use it
 * to allow following that the timing-based suppressions would otherwise block
 * -- but only when no gesture or foreign space change has happened since, so
 * that continuous typing cannot authorise following unrelated churn.
 *
 * @param withinSeconds Look-back window.
 * @return true if a key was pressed within the window and nothing has
 *         superseded it.
 */
bool iss_keystroke_is_latest_intent(double withinSeconds);

/**
 * @brief Returns true when another process recently drove a space change.
 *
 * Third-party tools (e.g. Mac Mouse Fix) switch spaces by synthesizing
 * dock-control events. The space changes that result activate whichever app
 * they reveal, and following those activations cascades. Observed in the
 * event tap, so it does not depend on notification ordering.
 *
 * @param withinSeconds Look-back window.
 * @return true if such an event occurred within the window.
 */
bool iss_recent_foreign_space_gesture(double withinSeconds);

/**
 * @brief Returns true when a real non-horizontal gesture happened recently.
 *
 * Mission Control and App Exposé are opened with vertical swipes, which churn
 * app activation and window focus; callers that follow those signals should
 * stand down briefly afterwards. Observed directly by the event tap, so this
 * does not depend on the per-release window-layer overlay heuristics.
 *
 * @param withinSeconds Look-back window.
 * @return true if such a gesture occurred within the window.
 */
bool iss_recent_mission_control_gesture(double withinSeconds);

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
