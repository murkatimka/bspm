#ifndef BSPM_AX_H
#define BSPM_AX_H

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "park_geom.h"

/*
 * Check Accessibility trust at startup. If access is missing, prints a clear
 * message to stderr and returns false (the daemon exits with status 1).
 */
bool ax_check_permissions(void);

typedef struct {
    char app_name[128];
    char bundle_id[128];
} AxAppInfo;

/*
 * Resolve the application display/bundle name and bundle identifier for pid.
 * Fills out_info; returns true when at least app_name or bundle_id is non-empty.
 */
bool ax_get_app_info(pid_t pid, AxAppInfo *out_info);

/*
 * Copy the AX title of window into out_buf as UTF-8.
 * Returns true only when a non-empty title was read.
 */
bool ax_get_window_title(AXUIElementRef window, char *out_buf, size_t out_cap);

typedef struct {
    uint32_t window_id;      /* CGWindowID */
    pid_t pid;
    AXUIElementRef element;  /* Owned by AxWindowList; released by destroy. */
} AxWindow;

typedef struct {
    AxWindow *windows;
    size_t count;
} AxWindowList;

/*
 * Enumerate open AXWindow windows that are settable for position and size.
 * System panels, Dock and zero-sized windows are ignored. Dialogs are returned
 * so callers can classify and permanently ignore their explicit subroles.
 * On success the caller must call ax_window_list_destroy().
 */
bool ax_list_windows(AxWindowList *list);
void ax_window_list_destroy(AxWindowList *list);

/* Read the current window frame. Returns true if position and size were read. */
bool ax_get_window_frame(AXUIElementRef window, double *x, double *y,
                         double *w, double *h);

/* Move and resize a window frame. Returns true if both attributes were set. */
bool ax_move_resize(AXUIElementRef window, CGRect frame);
bool ax_get_window_id(AXUIElementRef window, uint32_t *out_wid);
bool ax_window_is_manageable_element(AXUIElementRef window, CGRect *out_frame);
bool ax_get_window_size_live(AXUIElementRef window,
                             double *width, double *height);
bool ax_collect_manageable_window_ids(uint32_t *out_ids, size_t capacity,
                                      size_t *out_count);

/* Move only the window position (no size read or write). */
bool ax_move_only(AXUIElementRef window, double x, double y);

/* Single position-only move attempts even when the PID is throttled. */
bool ax_move_only_bypass_throttle(AXUIElementRef window, double x, double y);
bool ax_pid_is_throttled_status(pid_t pid);

/* Read process start time (sec/usec) via proc_pidinfo. */
bool ax_get_process_start_time(pid_t pid, uint64_t *out_sec,
                               uint64_t *out_usec);

/* Return a retained AX window matching pid and CGWindowID, or NULL. */
AXUIElementRef ax_copy_window_ref(pid_t pid, uint32_t window_id);

/* Active display bounds and main display bounds for restore clamping. */
size_t ax_get_active_display_bounds(ParkRect *out, size_t capacity);
ParkRect ax_get_main_display_bounds(void);

/*
 * Timeout-aware AX helpers. Every created element uses the centralized 0.15s
 * messaging timeout; ax_copy_attribute_value also applies it to elements
 * supplied by observers before reading the attribute.
 */
AXUIElementRef ax_create_application(pid_t pid);
AXUIElementRef ax_create_system_wide(void);
AXError ax_copy_attribute_value(AXUIElementRef element, CFStringRef attribute,
                                CFTypeRef *out_value);

/* Batch EUI disable/restore operations across multiple window moves. */
void ax_batch_begin(void);
void ax_batch_end(void);

/*
 * Pending EUI=true restore queue. These functions retry restores that were
 * throttled, timed out, or deferred past the batch time budget. Call
 * ax_flush_pending_eui_restores from an existing timer when count > 0.
 */
size_t ax_pending_eui_restore_count(void);
size_t ax_flush_pending_eui_restores(void);

typedef enum {
    AX_WIN_STANDARD = 0,    /* Normal window, safe to tile. */
    AX_WIN_NON_RESIZABLE,   /* Normal window, size attribute is not settable. */
    AX_WIN_DIALOG_OR_POPUP, /* Explicit dialog/floating subrole. */
    AX_WIN_UNKNOWN,         /* AXWindow with temporarily unknown/empty subrole. */
    AX_WIN_INVALID          /* Not an AXWindow, timed out or throttled. */
} AxWindowKind;

/* Classify a window by role, subrole and size-settable capability. */
AxWindowKind ax_classify_window(AXUIElementRef window);

typedef enum {
    AX_PARK_BOTTOM_RIGHT = 0, /* Default: bottom-right of the main display. */
    AX_PARK_BOTTOM_LEFT,      /* Bottom-left of the main display. */
    AX_PARK_OUTER_RIGHT,      /* Bottom-right of the right-most real display. */
    AX_PARK_OUTER_LEFT        /* Bottom-left of the left-most real display. */
} AxParkCorner;

typedef struct {
    AxParkCorner corner;
    int display_index; /* 0 = main display; 1..N = active display index. */
} AxParkConfig;

#define AX_PARK_SLIVER_PX 8.0

/* Invalidate the cached display snapshot, parked geometry and clamp result. */
void ax_invalidate_park_cache(void);

/* Compute a parking point for a window of width win_w. */
bool ax_get_park_point(const AxParkConfig *cfg, double win_w,
                       double *out_x, double *out_y);

/* Test whether a point lies inside the configured parking zone. */
bool ax_is_point_in_park_zone(const AxParkConfig *cfg, double x, double y,
                              double tolerance);

/* Test whether a full window frame is off-screen across every active display. */
bool ax_is_frame_offscreen(const AxParkConfig *cfg, double x, double y,
                           double w, double h, double sliver_px);

/*
 * Observe the result of a park move once per topology generation, recording
 * any WindowServer-clamped position in the park cache.
 */
void ax_park_observe_move(const AxParkConfig *cfg, AXUIElementRef window,
                          double requested_x, double requested_y);

/*
 * Activate the window's process via kAXFrontmostAttribute, mark the window as
 * main and raise it with kAXRaiseAction.
 */
bool ax_focus(AXUIElementRef window);

/* Close a window by pressing its AX close button. */
bool ax_close(AXUIElementRef window);

/*
 * Probe a window with a single kAXRoleAttribute read. Sets *out_valid to false
 * only for NULL/invalid/no-value elements (busy/timed-out remain valid) and
 * *out_alive to true only when the read succeeded.
 */
void ax_probe_window(AXUIElementRef window, bool *out_valid, bool *out_alive);

/* Window state queries. */
bool ax_pid_is_hidden(pid_t pid);
bool ax_window_is_fullscreen(AXUIElementRef window);
bool ax_window_is_minimized(AXUIElementRef window);
bool ax_window_is_alive(AXUIElementRef window);

/*
 * Read kAXRoleAttribute with the Circuit Breaker. Returns false only when the
 * element is NULL, invalid (kAXErrorInvalidUIElement) or has no value
 * (kAXErrorNoValue); busy/timed-out elements are treated as still valid.
 */
bool ax_is_window_valid(AXUIElementRef window);

/*
 * Snapshot all live CGWindowIDs (layer 0) across the whole session, including
 * off-screen/hidden windows. Returns up to max_count IDs in out_ids and stores
 * the written count in *out_count.
 */
bool ax_collect_all_window_ids(uint32_t *out_ids, size_t max_count, size_t *out_count);

typedef void (*AxEventCallback)(AXObserverRef observer,
                                AXUIElementRef element,
                                CFStringRef notification,
                                void *context);

typedef struct AxObserverHandle AxObserverHandle;

/*
 * Subscribe to window/application notifications for pid:
 *   kAXWindowCreatedNotification
 *   kAXUIElementDestroyedNotification
 *   kAXFocusedWindowChangedNotification
 *   kAXApplicationActivatedNotification
 * The observer source is added to CFRunLoopGetMain(). Destroy with
 * ax_observer_destroy(), which removes the source and releases all CF objects.
 */
AxObserverHandle *ax_observer_create(pid_t pid, AxEventCallback callback, void *context);
void ax_observer_destroy(AxObserverHandle *handle);

/* Return the borrowed AXObserverRef owned by handle. */
AXObserverRef ax_observer_get_ref(AxObserverHandle *handle);

/*
 * Subscribe/unsubscribe kAXUIElementDestroyedNotification for one window.
 * Registration succeeds when the notification is newly registered or was
 * already registered.
 */
bool ax_observe_window_destroyed(AXObserverRef observer, AXUIElementRef window, void *refcon);
void ax_unobserve_window_destroyed(AXObserverRef observer, AXUIElementRef window);

#endif /* BSPM_AX_H */
