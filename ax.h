#ifndef BSPM_AX_H
#define BSPM_AX_H

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/*
 * Check Accessibility trust at startup. If access is missing, prints a clear
 * message to stderr and returns false (the daemon exits with status 1).
 */
bool ax_check_permissions(void);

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
 * Enumerate open standard windows (kAXStandardWindowSubrole) that are settable
 * for position and size. Ignore system panels, Dock and zero-sized windows.
 * On success the caller must call ax_window_list_destroy().
 */
bool ax_list_windows(AxWindowList *list);
void ax_window_list_destroy(AxWindowList *list);

/* Move and resize a window frame. Returns true if both attributes were set. */
bool ax_move_resize(AXUIElementRef window, CGRect frame);

/*
 * Activate the window's process via kAXFrontmostAttribute, mark the window as
 * main and raise it with kAXRaiseAction.
 */
bool ax_focus(AXUIElementRef window);

/* Close a window by pressing its AX close button. */
bool ax_close(AXUIElementRef window);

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

#endif /* BSPM_AX_H */
