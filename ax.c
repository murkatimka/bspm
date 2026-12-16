#include "ax.h"

#include <stdio.h>
#include <stdlib.h>

static const CFStringRef kAxNotifications[] = {
    kAXWindowCreatedNotification,
    kAXUIElementDestroyedNotification,
    kAXFocusedWindowChangedNotification,
    kAXApplicationActivatedNotification,
};

#define AX_NOTIFICATION_COUNT (sizeof(kAxNotifications) / sizeof(kAxNotifications[0]))

struct AxObserverHandle {
    AXObserverRef observer;
    AXUIElementRef app;
    CFRunLoopSourceRef source;
    pid_t pid;
    AxEventCallback callback;
    void *context;
};

bool ax_check_permissions(void)
{
    const void *keys[] = { kAXTrustedCheckOptionPrompt };
    const void *values[] = { kCFBooleanTrue };
    CFDictionaryRef options = CFDictionaryCreate(kCFAllocatorDefault,
                                                  keys,
                                                  values,
                                                  1,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);

    Boolean trusted = false;
    if (options != NULL) {
        trusted = AXIsProcessTrustedWithOptions(options);
        CFRelease(options);
    } else {
        trusted = AXIsProcessTrusted();
    }

    if (!trusted) {
        fputs("bspm: Accessibility permissions are required.\n"
              "Grant access in System Settings > Privacy & Security > Accessibility and restart bspm.\n",
              stderr);
        return false;
    }
    return true;
}

static bool dict_get_int64(CFDictionaryRef dict, CFStringRef key, int64_t *out)
{
    CFTypeRef value = CFDictionaryGetValue(dict, key);
    if (value == NULL || CFGetTypeID(value) != CFNumberGetTypeID()) {
        return false;
    }
    return CFNumberGetValue((CFNumberRef)value, kCFNumberSInt64Type, out) != 0;
}

typedef struct {
    uint32_t window_id;
    pid_t pid;
    CGRect bounds;
    bool used;
} CgWindow;

static double abs_double(double value)
{
    return value < 0.0 ? -value : value;
}

static CgWindow *match_cg_window(CgWindow *candidates, size_t count,
                                 pid_t pid, CGRect frame)
{
    CgWindow *best = NULL;
    double best_score = 0.0;

    for (size_t i = 0; i < count; i++) {
        CgWindow *candidate = &candidates[i];
        if (candidate->used || candidate->pid != pid) {
            continue;
        }

        double dx = abs_double(candidate->bounds.origin.x - frame.origin.x);
        double dy = abs_double(candidate->bounds.origin.y - frame.origin.y);
        double dw = abs_double(candidate->bounds.size.width - frame.size.width);
        double dh = abs_double(candidate->bounds.size.height - frame.size.height);
        double max_diff = dx;
        if (dy > max_diff) {
            max_diff = dy;
        }
        if (dw > max_diff) {
            max_diff = dw;
        }
        if (dh > max_diff) {
            max_diff = dh;
        }

        if (max_diff <= 32.0) {
            double score = dx + dy + dw + dh;
            if (best == NULL || score < best_score) {
                best = candidate;
                best_score = score;
            }
        }
    }

    if (best != NULL) {
        best->used = true;
        return best;
    }

    /* If there is only one candidate left for this pid, use it as a fallback. */
    CgWindow *only = NULL;
    size_t remaining = 0;
    for (size_t i = 0; i < count; i++) {
        if (candidates[i].used || candidates[i].pid != pid) {
            continue;
        }
        only = &candidates[i];
        remaining++;
        if (remaining > 1) {
            break;
        }
    }
    if (remaining == 1 && only != NULL) {
        only->used = true;
        return only;
    }
    return NULL;
}

static bool copy_ax_frame(AXUIElementRef window, CGRect *out_frame)
{
    CFTypeRef position_ref = NULL;
    CFTypeRef size_ref = NULL;
    CGPoint origin = {0.0, 0.0};
    CGSize size = {0.0, 0.0};
    bool ok = false;

    if (AXUIElementCopyAttributeValue(window, kAXPositionAttribute, &position_ref) != kAXErrorSuccess ||
        position_ref == NULL || CFGetTypeID(position_ref) != AXValueGetTypeID()) {
        goto cleanup;
    }
    if (!AXValueGetValue((AXValueRef)position_ref, kAXValueCGPointType, &origin)) {
        goto cleanup;
    }

    if (AXUIElementCopyAttributeValue(window, kAXSizeAttribute, &size_ref) != kAXErrorSuccess ||
        size_ref == NULL || CFGetTypeID(size_ref) != AXValueGetTypeID()) {
        goto cleanup;
    }
    if (!AXValueGetValue((AXValueRef)size_ref, kAXValueCGSizeType, &size)) {
        goto cleanup;
    }

    if (!(size.width > 0.0) || !(size.height > 0.0)) {
        goto cleanup;
    }

    *out_frame = CGRectMake(origin.x, origin.y, size.width, size.height);
    ok = true;

cleanup:
    if (position_ref != NULL) {
        CFRelease(position_ref);
    }
    if (size_ref != NULL) {
        CFRelease(size_ref);
    }
    return ok;
}

static bool ax_window_is_manageable(AXUIElementRef window, CGRect *out_frame)
{
    CFTypeRef subrole_ref = NULL;
    bool standard = false;

    if (AXUIElementCopyAttributeValue(window, kAXSubroleAttribute, &subrole_ref) != kAXErrorSuccess ||
        subrole_ref == NULL || CFGetTypeID(subrole_ref) != CFStringGetTypeID()) {
        if (subrole_ref != NULL) {
            CFRelease(subrole_ref);
        }
        return false;
    }

    standard = CFEqual(subrole_ref, kAXStandardWindowSubrole);
    CFRelease(subrole_ref);
    if (!standard) {
        return false;
    }

    Boolean settable = false;
    if (AXUIElementIsAttributeSettable(window, kAXSizeAttribute, &settable) != kAXErrorSuccess ||
        !settable) {
        return false;
    }
    settable = false;
    if (AXUIElementIsAttributeSettable(window, kAXPositionAttribute, &settable) != kAXErrorSuccess ||
        !settable) {
        return false;
    }

    if (!copy_ax_frame(window, out_frame)) {
        return false;
    }
    if (!(out_frame->size.width > 0.0) || !(out_frame->size.height > 0.0)) {
        return false;
    }
    return true;
}

static bool ax_window_list_push(AxWindowList *list, uint32_t window_id,
                                pid_t pid, AXUIElementRef element)
{
    AxWindow *grown = realloc(list->windows, (list->count + 1) * sizeof(*grown));
    if (grown == NULL) {
        return false;
    }
    list->windows = grown;
    list->windows[list->count].window_id = window_id;
    list->windows[list->count].pid = pid;
    list->windows[list->count].element = (AXUIElementRef)CFRetain(element);
    list->count++;
    return true;
}

static void collect_windows_for_pid(pid_t pid, CgWindow *candidates, size_t candidate_count,
                                    AxWindowList *list)
{
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (app == NULL) {
        return;
    }

    CFTypeRef windows_ref = NULL;
    if (AXUIElementCopyAttributeValue(app, kAXWindowsAttribute, &windows_ref) != kAXErrorSuccess ||
        windows_ref == NULL || CFGetTypeID(windows_ref) != CFArrayGetTypeID()) {
        if (windows_ref != NULL) {
            CFRelease(windows_ref);
        }
        CFRelease(app);
        return;
    }

    CFArrayRef ax_windows = (CFArrayRef)windows_ref;
    CFIndex ax_count = CFArrayGetCount(ax_windows);
    for (CFIndex i = 0; i < ax_count; i++) {
        AXUIElementRef window = (AXUIElementRef)CFArrayGetValueAtIndex(ax_windows, i);
        if (window == NULL || CFGetTypeID(window) != AXUIElementGetTypeID()) {
            continue;
        }

        CGRect frame;
        if (!ax_window_is_manageable(window, &frame)) {
            continue;
        }

        CgWindow *match = match_cg_window(candidates, candidate_count, pid, frame);
        if (match == NULL) {
            continue;
        }
        ax_window_list_push(list, match->window_id, pid, window);
    }

    CFRelease(windows_ref);
    CFRelease(app);
}

bool ax_list_windows(AxWindowList *list)
{
    if (list == NULL) {
        return false;
    }
    list->windows = NULL;
    list->count = 0;

    CFArrayRef cg_list = CGWindowListCopyWindowInfo(kCGWindowListOptionAll |
                                                        kCGWindowListExcludeDesktopElements,
                                                    kCGNullWindowID);
    if (cg_list == NULL) {
        return false;
    }

    CgWindow *candidates = NULL;
    size_t candidate_count = 0;
    size_t capacity = 0;

    CFIndex cg_count = CFArrayGetCount(cg_list);
    for (CFIndex i = 0; i < cg_count; i++) {
        CFTypeRef item = CFArrayGetValueAtIndex(cg_list, i);
        if (item == NULL || CFGetTypeID(item) != CFDictionaryGetTypeID()) {
            continue;
        }
        CFDictionaryRef info = (CFDictionaryRef)item;

        int64_t layer = 0;
        if (!dict_get_int64(info, kCGWindowLayer, &layer) || layer != 0) {
            continue;
        }

        CFTypeRef owner = CFDictionaryGetValue(info, kCGWindowOwnerName);
        if (owner != NULL && CFGetTypeID(owner) == CFStringGetTypeID() &&
            CFEqual(owner, CFSTR("Dock"))) {
            continue;
        }

        int64_t pid_value = 0;
        if (!dict_get_int64(info, kCGWindowOwnerPID, &pid_value) ||
            pid_value <= 0 || pid_value > INT32_MAX) {
            continue;
        }

        int64_t window_number = 0;
        if (!dict_get_int64(info, kCGWindowNumber, &window_number) ||
            window_number <= 0 || window_number > UINT32_MAX) {
            continue;
        }

        CFTypeRef bounds_ref = CFDictionaryGetValue(info, kCGWindowBounds);
        if (bounds_ref == NULL || CFGetTypeID(bounds_ref) != CFDictionaryGetTypeID()) {
            continue;
        }
        CGRect bounds;
        if (!CGRectMakeWithDictionaryRepresentation((CFDictionaryRef)bounds_ref, &bounds)) {
            continue;
        }
        if (!(bounds.size.width > 0.0) || !(bounds.size.height > 0.0)) {
            continue;
        }

        bool duplicate = false;
        for (size_t j = 0; j < candidate_count; j++) {
            if (candidates[j].window_id == (uint32_t)window_number) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }

        if (candidate_count == capacity) {
            size_t new_capacity = capacity == 0 ? 32 : capacity * 2;
            CgWindow *grown = realloc(candidates, new_capacity * sizeof(*grown));
            if (grown == NULL) {
                break;
            }
            candidates = grown;
            capacity = new_capacity;
        }

        candidates[candidate_count].window_id = (uint32_t)window_number;
        candidates[candidate_count].pid = (pid_t)pid_value;
        candidates[candidate_count].bounds = bounds;
        candidates[candidate_count].used = false;
        candidate_count++;
    }

    for (size_t i = 0; i < candidate_count; i++) {
        pid_t pid = candidates[i].pid;
        bool already_processed = false;
        for (size_t j = 0; j < i; j++) {
            if (candidates[j].pid == pid) {
                already_processed = true;
                break;
            }
        }
        if (!already_processed) {
            collect_windows_for_pid(pid, candidates, candidate_count, list);
        }
    }

    free(candidates);
    CFRelease(cg_list);
    return true;
}

void ax_window_list_destroy(AxWindowList *list)
{
    if (list == NULL) {
        return;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (list->windows[i].element != NULL) {
            CFRelease(list->windows[i].element);
        }
    }
    free(list->windows);
    list->windows = NULL;
    list->count = 0;
}

bool ax_move_resize(AXUIElementRef window, CGRect frame)
{
    if (window == NULL) {
        return false;
    }
    if (!(frame.size.width >= 0.0) || !(frame.size.height >= 0.0)) {
        return false;
    }

    CGPoint position = frame.origin;
    CGSize size = frame.size;
    AXValueRef position_value = AXValueCreate(kAXValueCGPointType, &position);
    AXValueRef size_value = AXValueCreate(kAXValueCGSizeType, &size);
    if (position_value == NULL || size_value == NULL) {
        if (position_value != NULL) {
            CFRelease(position_value);
        }
        if (size_value != NULL) {
            CFRelease(size_value);
        }
        return false;
    }

    AXError pos_error = AXUIElementSetAttributeValue(window, kAXPositionAttribute, position_value);
    AXError size_error = AXUIElementSetAttributeValue(window, kAXSizeAttribute, size_value);

    CFRelease(position_value);
    CFRelease(size_value);
    return pos_error == kAXErrorSuccess && size_error == kAXErrorSuccess;
}

bool ax_focus(AXUIElementRef window)
{
    if (window == NULL) {
        return false;
    }

    pid_t pid = 0;
    if (AXUIElementGetPid(window, &pid) != kAXErrorSuccess || pid <= 0) {
        return false;
    }

    AXUIElementRef app = AXUIElementCreateApplication(pid);
    if (app == NULL) {
        return false;
    }

    bool ok = true;
    if (AXUIElementSetAttributeValue(app, kAXFrontmostAttribute, kCFBooleanTrue) != kAXErrorSuccess) {
        ok = false;
    }
    if (AXUIElementSetAttributeValue(window, kAXMainAttribute, kCFBooleanTrue) != kAXErrorSuccess) {
        ok = false;
    }
    if (AXUIElementPerformAction(window, kAXRaiseAction) != kAXErrorSuccess) {
        ok = false;
    }

    CFRelease(app);
    return ok;
}

bool ax_close(AXUIElementRef window)
{
    if (window == NULL) {
        return false;
    }

    CFTypeRef close_button_ref = NULL;
    if (AXUIElementCopyAttributeValue(window, kAXCloseButtonAttribute, &close_button_ref) != kAXErrorSuccess ||
        close_button_ref == NULL || CFGetTypeID(close_button_ref) != AXUIElementGetTypeID()) {
        if (close_button_ref != NULL) {
            CFRelease(close_button_ref);
        }
        return false;
    }

    AXError error = AXUIElementPerformAction((AXUIElementRef)close_button_ref, kAXPressAction);
    CFRelease(close_button_ref);
    return error == kAXErrorSuccess;
}

static void ax_observer_callback(AXObserverRef observer, AXUIElementRef element,
                                 CFStringRef notification, void *refcon)
{
    AxObserverHandle *handle = (AxObserverHandle *)refcon;
    if (handle != NULL && handle->callback != NULL) {
        handle->callback(observer, element, notification, handle->context);
    }
}

AxObserverHandle *ax_observer_create(pid_t pid, AxEventCallback callback, void *context)
{
    if (pid <= 0 || callback == NULL) {
        return NULL;
    }

    AXObserverRef observer = NULL;
    if (AXObserverCreate(pid, ax_observer_callback, &observer) != kAXErrorSuccess ||
        observer == NULL) {
        return NULL;
    }

    AxObserverHandle *handle = calloc(1, sizeof(*handle));
    if (handle == NULL) {
        CFRelease(observer);
        return NULL;
    }
    handle->observer = observer;
    handle->pid = pid;
    handle->callback = callback;
    handle->context = context;

    handle->app = AXUIElementCreateApplication(pid);
    if (handle->app == NULL) {
        CFRelease(observer);
        free(handle);
        return NULL;
    }

    size_t added = 0;
    for (size_t i = 0; i < AX_NOTIFICATION_COUNT; i++) {
        AXError error = AXObserverAddNotification(handle->observer, handle->app,
                                                  kAxNotifications[i], handle);
        if (error == kAXErrorSuccess || error == kAXErrorNotificationAlreadyRegistered) {
            added++;
        }
    }

    if (added == 0) {
        CFRelease(handle->app);
        CFRelease(handle->observer);
        free(handle);
        return NULL;
    }

    handle->source = AXObserverGetRunLoopSource(handle->observer);
    if (handle->source == NULL) {
        for (size_t i = 0; i < AX_NOTIFICATION_COUNT; i++) {
            (void)AXObserverRemoveNotification(handle->observer, handle->app, kAxNotifications[i]);
        }
        CFRelease(handle->app);
        CFRelease(handle->observer);
        free(handle);
        return NULL;
    }

    CFRunLoopAddSource(CFRunLoopGetMain(), handle->source, kCFRunLoopCommonModes);
    return handle;
}

void ax_observer_destroy(AxObserverHandle *handle)
{
    if (handle == NULL) {
        return;
    }

    if (handle->source != NULL) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), handle->source, kCFRunLoopCommonModes);
        handle->source = NULL;
    }
    if (handle->observer != NULL && handle->app != NULL) {
        for (size_t i = 0; i < AX_NOTIFICATION_COUNT; i++) {
            (void)AXObserverRemoveNotification(handle->observer, handle->app, kAxNotifications[i]);
        }
    }
    if (handle->app != NULL) {
        CFRelease(handle->app);
    }
    if (handle->observer != NULL) {
        CFRelease(handle->observer);
    }
    free(handle);
}
