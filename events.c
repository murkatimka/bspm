#include "bspm_internal.h"

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_signal_pipe[2] = {-1, -1};
static volatile sig_atomic_t g_signal_write_fd = -1;

static AppObserver *find_observer(Daemon *daemon, pid_t pid);
static void ensure_observer(Daemon *daemon, pid_t pid);
static void remove_observer(Daemon *daemon, pid_t pid);
static void daemon_event_callback(AXObserverRef observer, AXUIElementRef element,
                                  CFStringRef notification, void *context);
static void schedule_display_reconfig(Daemon *daemon);
static void retry_sync_timer_cb(CFRunLoopTimerRef timer, void *info);
static void launch_watch_timer_cb(CFRunLoopTimerRef timer, void *info);

static void stop_signal_handler(int signal_number)
{
    (void)signal_number;
    int fd = (int)g_signal_write_fd;
    if (fd >= 0) {
        char byte = 1;
        ssize_t result = write(fd, &byte, 1);
        (void)result;
    }
}

static void signal_pipe_callback(CFSocketRef socket_ref, CFSocketCallBackType type,
                                 CFDataRef address, const void *data, void *info)
{
    (void)type;
    (void)address;
    (void)data;
    (void)info;

    int fd = CFSocketGetNative(socket_ref);
    if (fd >= 0) {
        char buffer[64];
        while (read(fd, buffer, sizeof(buffer)) > 0) {
        }
    }
    CFRunLoopStop(CFRunLoopGetMain());
}

bool setup_signals(Daemon *daemon)
{
    if (pipe(g_signal_pipe) != 0) {
        return false;
    }
    for (int i = 0; i < 2; i++) {
        set_cloexec(g_signal_pipe[i]);
        int flags = fcntl(g_signal_pipe[i], F_GETFL, 0);
        if (flags >= 0) {
            (void)fcntl(g_signal_pipe[i], F_SETFL, flags | O_NONBLOCK);
        }
    }
    g_signal_write_fd = g_signal_pipe[1];

    CFSocketContext context = {0, daemon, NULL, NULL, NULL};
    int read_fd = g_signal_pipe[0];
    daemon->signal_socket = CFSocketCreateWithNative(kCFAllocatorDefault, read_fd,
                                                     kCFSocketReadCallBack,
                                                     signal_pipe_callback, &context);
    if (daemon->signal_socket != NULL) {
        g_signal_pipe[0] = -1;
        daemon->signal_source = CFSocketCreateRunLoopSource(kCFAllocatorDefault,
                                                             daemon->signal_socket, 0);
        if (daemon->signal_source != NULL) {
            CFRunLoopAddSource(CFRunLoopGetMain(), daemon->signal_source,
                               kCFRunLoopCommonModes);
        }
    }

    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = stop_signal_handler;
    sigemptyset(&action.sa_mask);
    (void)sigaction(SIGINT, &action, NULL);
    (void)sigaction(SIGTERM, &action, NULL);
    (void)sigaction(SIGHUP, &action, NULL);
    (void)sigaction(SIGQUIT, &action, NULL);

    struct sigaction ignore;
    memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    (void)sigaction(SIGPIPE, &ignore, NULL);
    (void)sigaction(SIGCHLD, &ignore, NULL);
    return true;
}

void cleanup_signals(Daemon *daemon)
{
    if (daemon->signal_source != NULL) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), daemon->signal_source, kCFRunLoopCommonModes);
        CFRelease(daemon->signal_source);
        daemon->signal_source = NULL;
    }
    if (daemon->signal_socket != NULL) {
        CFSocketInvalidate(daemon->signal_socket);
        CFRelease(daemon->signal_socket);
        daemon->signal_socket = NULL;
    }
    for (int i = 0; i < 2; i++) {
        if (g_signal_pipe[i] >= 0) {
            close(g_signal_pipe[i]);
            g_signal_pipe[i] = -1;
        }
    }
    g_signal_write_fd = -1;
}

static double retry_backoff_delay(int attempt)
{
    switch (attempt) {
    case 0:
        return 0.04;
    case 1:
        return 0.08;
    case 2:
        return 0.15;
    case 3:
        return 0.30;
    case 4:
        return 0.60;
    default:
        return 1.0;
    }
}

bool daemon_display_unavailable(const Daemon *daemon)
{
    if (daemon == NULL) {
        return true;
    }
    return daemon->system_asleep || daemon->screen_locked ||
           CGDisplayIsAsleep(CGMainDisplayID());
}

#define LAUNCH_WATCH_CAP 8
#define LAUNCH_WATCH_INTERVAL_SEC 0.004
#define LAUNCH_WATCH_RESYNC_SEC 0.020
#define LAUNCH_WATCH_TIMEOUT_SEC 0.80

typedef struct {
    pid_t pid;
    CFAbsoluteTime deadline;
    CFAbsoluteTime next_sync_at;
    uint32_t last_wid;
    bool last_onscreen;
} LaunchWatchSlot;

static LaunchWatchSlot g_launch_watches[LAUNCH_WATCH_CAP];
static size_t g_launch_watch_count = 0;
static CFRunLoopTimerRef g_launch_watch_timer = NULL;

static void launch_watch_stop_timer(void)
{
    if (g_launch_watch_timer != NULL) {
        CFRunLoopTimerInvalidate(g_launch_watch_timer);
        CFRelease(g_launch_watch_timer);
        g_launch_watch_timer = NULL;
    }
}

static bool launch_watch_contains(pid_t pid)
{
    for (size_t i = 0; i < g_launch_watch_count; i++) {
        if (g_launch_watches[i].pid == pid) {
            return true;
        }
    }
    return false;
}

static void launch_watch_remove_pid(pid_t pid)
{
    for (size_t i = 0; i < g_launch_watch_count; i++) {
        if (g_launch_watches[i].pid == pid) {
            g_launch_watch_count--;
            if (i != g_launch_watch_count) {
                g_launch_watches[i] = g_launch_watches[g_launch_watch_count];
            }
            break;
        }
    }
    if (g_launch_watch_count == 0) {
        launch_watch_stop_timer();
    }
}

static void launch_watch_clear_all(void)
{
    g_launch_watch_count = 0;
    launch_watch_stop_timer();
}

static void launch_watch_probe(const pid_t *pids, size_t n,
                               uint32_t *out_wids, bool *out_onscreen,
                               bool *out_found)
{
    for (size_t i = 0; i < n; i++) {
        out_wids[i] = 0;
        out_onscreen[i] = false;
        out_found[i] = false;
    }
    if (n == 0) {
        return;
    }
    if (n > LAUNCH_WATCH_CAP) {
        n = LAUNCH_WATCH_CAP;
    }
    double best_area[LAUNCH_WATCH_CAP];
    for (size_t i = 0; i < n; i++) {
        best_area[i] = 0.0;
    }
    CFArrayRef cg_list = CGWindowListCopyWindowInfo(
        kCGWindowListOptionAll | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (cg_list == NULL) {
        return;
    }
    CFIndex count = CFArrayGetCount(cg_list);
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef info =
            (CFDictionaryRef)CFArrayGetValueAtIndex(cg_list, i);
        if (info == NULL || CFGetTypeID(info) != CFDictionaryGetTypeID()) {
            continue;
        }
        CFNumberRef layer_ref = CFDictionaryGetValue(info, kCGWindowLayer);
        int layer = -1;
        if (layer_ref == NULL ||
            CFGetTypeID(layer_ref) != CFNumberGetTypeID() ||
            !CFNumberGetValue(layer_ref, kCFNumberIntType, &layer) ||
            layer != 0) {
            continue;
        }
        CFNumberRef pid_ref = CFDictionaryGetValue(info, kCGWindowOwnerPID);
        int owner_pid = 0;
        if (pid_ref == NULL ||
            CFGetTypeID(pid_ref) != CFNumberGetTypeID() ||
            !CFNumberGetValue(pid_ref, kCFNumberIntType, &owner_pid) ||
            owner_pid <= 0) {
            continue;
        }
        size_t match = n;
        for (size_t j = 0; j < n; j++) {
            if (pids[j] == (pid_t)owner_pid) {
                match = j;
                break;
            }
        }
        if (match == n) {
            continue;
        }
        CFNumberRef wid_ref = CFDictionaryGetValue(info, kCGWindowNumber);
        int64_t wid64 = 0;
        if (wid_ref == NULL ||
            CFGetTypeID(wid_ref) != CFNumberGetTypeID() ||
            !CFNumberGetValue(wid_ref, kCFNumberSInt64Type, &wid64) ||
            wid64 <= 0 || wid64 > UINT32_MAX) {
            continue;
        }
        CFTypeRef bounds_ref = CFDictionaryGetValue(info, kCGWindowBounds);
        if (bounds_ref == NULL ||
            CFGetTypeID(bounds_ref) != CFDictionaryGetTypeID()) {
            continue;
        }
        CGRect bounds = CGRectZero;
        if (!CGRectMakeWithDictionaryRepresentation((CFDictionaryRef)bounds_ref,
                                                    &bounds)) {
            continue;
        }
        if (bounds.size.width < 350.0 || bounds.size.height < 250.0) {
            continue;
        }
        bool onscreen = false;
        CFTypeRef onscreen_ref = CFDictionaryGetValue(info,
                                                      kCGWindowIsOnscreen);
        if (onscreen_ref != NULL &&
            CFGetTypeID(onscreen_ref) == CFBooleanGetTypeID()) {
            onscreen = CFBooleanGetValue((CFBooleanRef)onscreen_ref) == true;
        }
        double area = bounds.size.width * bounds.size.height;
        if (out_found[match]) {
            if (onscreen != out_onscreen[match]) {
                if (!onscreen) {
                    continue;
                }
            } else if (area <= best_area[match]) {
                continue;
            }
        }
        out_found[match] = true;
        out_wids[match] = (uint32_t)wid64;
        out_onscreen[match] = onscreen;
        best_area[match] = area;
    }
    CFRelease(cg_list);
}

static bool launch_watch_add(Daemon *daemon, pid_t pid)
{
    if (pid <= 0) {
        return false;
    }
    size_t slot_index = g_launch_watch_count;
    for (size_t i = 0; i < g_launch_watch_count; i++) {
        if (g_launch_watches[i].pid == pid) {
            slot_index = i;
            break;
        }
    }
    if (slot_index == g_launch_watch_count) {
        if (g_launch_watch_count >= LAUNCH_WATCH_CAP) {
            return false;
        }
        g_launch_watches[g_launch_watch_count].pid = pid;
        g_launch_watch_count++;
    }
    LaunchWatchSlot *slot = &g_launch_watches[slot_index];
    slot->deadline = CFAbsoluteTimeGetCurrent() + LAUNCH_WATCH_TIMEOUT_SEC;
    slot->next_sync_at = 0.0;
    slot->last_wid = 0;
    slot->last_onscreen = false;
    if (g_launch_watch_timer == NULL) {
        CFRunLoopTimerContext context = {0, daemon, NULL, NULL, NULL};
        CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
        CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
            kCFAllocatorDefault, now + LAUNCH_WATCH_INTERVAL_SEC,
            LAUNCH_WATCH_INTERVAL_SEC, 0, 0, launch_watch_timer_cb, &context);
        if (timer == NULL) {
            launch_watch_remove_pid(pid);
            return false;
        }
        CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
        g_launch_watch_timer = timer;
    }
    return true;
}

static void launch_watch_timer_cb(CFRunLoopTimerRef timer, void *info)
{
    (void)timer;
    Daemon *d = (Daemon *)info;
    if (d == NULL || d->shutting_down || daemon_display_unavailable(d)) {
        launch_watch_clear_all();
        return;
    }
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    pid_t expired[LAUNCH_WATCH_CAP];
    size_t expired_count = 0;
    for (size_t i = 0; i < g_launch_watch_count;) {
        pid_t pid = g_launch_watches[i].pid;
        if (now >= g_launch_watches[i].deadline) {
            if (expired_count < LAUNCH_WATCH_CAP) {
                expired[expired_count++] = pid;
            }
            launch_watch_remove_pid(pid);
        } else {
            i++;
        }
    }
    pid_t pids[LAUNCH_WATCH_CAP];
    size_t active_count = g_launch_watch_count;
    for (size_t i = 0; i < active_count; i++) {
        pids[i] = g_launch_watches[i].pid;
    }
    uint32_t wids[LAUNCH_WATCH_CAP];
    bool onscreen[LAUNCH_WATCH_CAP];
    bool found[LAUNCH_WATCH_CAP];
    launch_watch_probe(pids, active_count, wids, onscreen, found);
    for (size_t i = 0; i < active_count; i++) {
        if (!found[i]) {
            continue;
        }
        pid_t pid = pids[i];
        size_t slot_index = g_launch_watch_count;
        for (size_t j = 0; j < g_launch_watch_count; j++) {
            if (g_launch_watches[j].pid == pid) {
                slot_index = j;
                break;
            }
        }
        if (slot_index == g_launch_watch_count) {
            continue;
        }
        LaunchWatchSlot *slot = &g_launch_watches[slot_index];
        bool trigger = (wids[i] != slot->last_wid) ||
                       (onscreen[i] && !slot->last_onscreen) ||
                       (now >= slot->next_sync_at);
        if (!trigger || d->is_applying_layout || d->syncing) {
            continue;
        }
        slot->last_wid = wids[i];
        slot->last_onscreen = onscreen[i];
        slot->next_sync_at = now + LAUNCH_WATCH_RESYNC_SEC;
        bool ran = sync_windows(d, false);
        if (ran && d->last_sync_changed &&
            find_observer(d, pid) != NULL) {
            launch_watch_remove_pid(pid);
        } else {
            for (size_t post_idx = 0; post_idx < g_launch_watch_count; post_idx++) {
                if (g_launch_watches[post_idx].pid == pid) {
                    g_launch_watches[post_idx].next_sync_at =
                        CFAbsoluteTimeGetCurrent() + LAUNCH_WATCH_RESYNC_SEC;
                    break;
                }
            }
        }
    }
    for (size_t i = 0; i < expired_count; i++) {
        pid_t pid = expired[i];
        if (find_observer(d, pid) == NULL) {
            ensure_observer(d, pid);
        }
    }
    if (g_launch_watch_count == 0) {
        launch_watch_stop_timer();
    }
}

static void launch_watch_handle_missing_observer(Daemon *daemon, pid_t pid,
                                                 double fallback_retry_delay)
{
    uint32_t wid = 0;
    bool ons = false;
    bool found = false;
    launch_watch_probe(&pid, 1, &wid, &ons, &found);
    if (found && !daemon->is_applying_layout && !daemon->syncing) {
        bool sync_ran = sync_windows(daemon, false);
        if (sync_ran && daemon->last_sync_changed &&
            find_observer(daemon, pid) != NULL) {
            return;
        }
    }
    if (launch_watch_add(daemon, pid)) {
        return;
    }
    ensure_observer(daemon, pid);
    if (daemon_display_unavailable(daemon)) {
        return;
    }
    if (find_observer(daemon, pid) != NULL &&
        !daemon->is_applying_layout && !daemon->syncing) {
        bool sync_ran = sync_windows(daemon, false);
        if (!sync_ran || !daemon->last_sync_changed) {
            request_retry_sync(daemon, fallback_retry_delay);
        }
    } else {
        request_retry_sync(daemon, fallback_retry_delay);
    }
}

void ws_on_app_launch(pid_t pid, void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL || daemon->shutting_down || pid <= 0) {
        return;
    }
    if (daemon_display_unavailable(daemon)) {
        return;
    }
    if (find_observer(daemon, pid) != NULL) {
        if (!daemon->is_applying_layout && !daemon->syncing) {
            bool sync_ran = sync_windows(daemon, false);
            if (!sync_ran || !daemon->last_sync_changed) {
                request_retry_sync(daemon, FAST_RETRY_SYNC_DELAY_SEC);
            }
        } else {
            request_retry_sync(daemon, FAST_RETRY_SYNC_DELAY_SEC);
        }
        return;
    }
    launch_watch_handle_missing_observer(daemon, pid,
                                         FAST_RETRY_SYNC_DELAY_SEC);
}

void ws_on_app_activate(pid_t pid, void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL || daemon->shutting_down || pid <= 0) {
        return;
    }
    if (!daemon_display_unavailable(daemon) &&
        find_observer(daemon, pid) == NULL && !launch_watch_contains(pid)) {
        launch_watch_handle_missing_observer(daemon, pid, 0.03);
    }
    if (!daemon_display_unavailable(daemon) &&
        !daemon->is_applying_layout &&
        CFAbsoluteTimeGetCurrent() >= daemon->ignore_layout_events_until) {
        AXUIElementRef app = ax_create_application(pid);
        if (app != NULL) {
            update_focus_from_element(daemon, app, pid, true);
            CFRelease(app);
        }
    }
}

void ws_on_app_hide(pid_t pid, void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    (void)pid;
    if (daemon == NULL || daemon->shutting_down) {
        return;
    }
    if (!daemon_display_unavailable(daemon)) {
        if (!daemon->is_applying_layout && !daemon->syncing) {
            (void)sync_windows(daemon, false);
        } else {
            request_retry_sync(daemon, 0.015);
        }
    }
}

void ws_on_app_unhide(pid_t pid, void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL || daemon->shutting_down) {
        return;
    }
    ensure_observer(daemon, pid);
    if (!daemon_display_unavailable(daemon)) {
        request_retry_sync(daemon, 0.03);
    }
}

void ws_on_app_terminate(pid_t pid, void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL || daemon->shutting_down || pid <= 0) {
        return;
    }
    bool had_observer = find_observer(daemon, pid) != NULL;
    launch_watch_remove_pid(pid);
    for (size_t i = 0; i < daemon->limbo.count; i++) {
        if (daemon->limbo.entries[i].pid == pid) {
            parked_ledger_forget_window(daemon,
                                        daemon->limbo.entries[i].window_id,
                                        true);
        }
    }
    (void)limbo_remove_pid(&daemon->limbo, pid);
    remove_observer(daemon, pid);
    if (had_observer && !daemon_display_unavailable(daemon)) {
        request_retry_sync(daemon, FAST_RETRY_SYNC_DELAY_SEC);
    }
}

void ws_on_screen_params_change(void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL || daemon->shutting_down) {
        return;
    }
    if (!daemon_display_unavailable(daemon)) {
        schedule_display_reconfig(daemon);
    }
}

void ws_on_sleep(void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL) {
        return;
    }
    daemon->system_asleep = true;
    launch_watch_clear_all();
    cancel_retry_sync_timer(daemon);
}

void ws_on_wake(void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL) {
        return;
    }
    daemon->system_asleep = false;
    daemon->wake_grace_until = CFAbsoluteTimeGetCurrent() + WAKE_GRACE_SEC;
    if (!daemon->screen_locked) {
        daemon->retry_sync_attempts = 0;
        daemon->retry_needed = false;
        daemon->retry_layout_needed = false;
        schedule_display_reconfig(daemon);
        request_retry_layout(daemon, 0.35);
        restore_on_display_available(daemon);
    }
}

void ws_on_screen_lock(void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL) {
        return;
    }
    daemon->screen_locked = true;
    launch_watch_clear_all();
    cancel_retry_sync_timer(daemon);
}

void ws_on_screen_unlock(void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL) {
        return;
    }
    daemon->screen_locked = false;
    daemon->wake_grace_until = CFAbsoluteTimeGetCurrent() + WAKE_GRACE_SEC;
    if (!daemon->system_asleep) {
        daemon->retry_sync_attempts = 0;
        daemon->retry_needed = false;
        daemon->retry_layout_needed = false;
        schedule_display_reconfig(daemon);
        request_retry_layout(daemon, 0.35);
        restore_on_display_available(daemon);
    }
}

static AppObserver *find_observer(Daemon *daemon, pid_t pid)
{
    for (size_t i = 0; i < daemon->observer_count; i++) {
        if (daemon->observers[i].pid == pid) {
            return &daemon->observers[i];
        }
    }
    return NULL;
}

static void ensure_observer(Daemon *daemon, pid_t pid)
{
    if (pid <= 0 || find_observer(daemon, pid) != NULL) {
        return;
    }
    AxObserverHandle *handle = ax_observer_create(pid, daemon_event_callback, daemon);
    if (handle == NULL) {
        return;
    }
    if (daemon->observer_count == daemon->observer_capacity) {
        size_t new_capacity = daemon->observer_capacity == 0 ? 8 : daemon->observer_capacity * 2;
        AppObserver *grown = realloc(daemon->observers, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            ax_observer_destroy(handle);
            return;
        }
        daemon->observers = grown;
        daemon->observer_capacity = new_capacity;
    }
    daemon->observers[daemon->observer_count].pid = pid;
    daemon->observers[daemon->observer_count].observer = handle;
    daemon->observer_count++;
}

static void remove_observer(Daemon *daemon, pid_t pid)
{
    if (daemon == NULL || pid <= 0) {
        return;
    }
    for (size_t i = 0; i < daemon->observer_count; i++) {
        if (daemon->observers[i].pid == pid) {
            if (daemon->observers[i].observer != NULL) {
                ax_observer_destroy(daemon->observers[i].observer);
            }
            size_t last = daemon->observer_count - 1;
            if (i != last) {
                daemon->observers[i] = daemon->observers[last];
            }
            daemon->observer_count = last;
            return;
        }
    }
}

void detach_node_notifications(Daemon *daemon, Node *node, pid_t pid)
{
    if (daemon == NULL || node == NULL || node->ax_ref == NULL) {
        return;
    }
    AXUIElementRef old_ref = (AXUIElementRef)node->ax_ref;
    if (daemon->pending_resize_ax != NULL &&
        CFEqual(daemon->pending_resize_ax, old_ref)) {
        cancel_resize_timer(daemon);
    }
    if (daemon->pending_move_ax != NULL &&
        CFEqual(daemon->pending_move_ax, old_ref)) {
        cancel_move_timer(daemon);
    }
    AppObserver *app = pid > 0 ? find_observer(daemon, pid) : NULL;
    if (app != NULL && app->observer != NULL) {
        AXObserverRef observer = ax_observer_get_ref(app->observer);
        if (observer != NULL) {
            (void)AXObserverRemoveNotification(observer, old_ref,
                                               kAXResizedNotification);
            (void)AXObserverRemoveNotification(observer, old_ref,
                                               kAXMovedNotification);
            ax_unobserve_window_destroyed(observer, old_ref);
        }
    }
}

bool rebind_node_ax_ref(Daemon *daemon, Node *node,
                               AXUIElementRef element, pid_t pid)
{
    if (daemon == NULL || node == NULL || element == NULL) {
        return false;
    }
    AXUIElementRef old_ref = (AXUIElementRef)node->ax_ref;
    if (old_ref != NULL && CFEqual(old_ref, element)) {
        return true;
    }
    pid_t old_pid = node_pid(daemon, node);
    if (old_ref != NULL) {
        detach_node_notifications(daemon, node, old_pid);
        node->ax_ref = NULL;
        CFRelease(old_ref);
    }
    node->ax_ref = (void *)CFRetain(element);
    observe_window(daemon, node->window_id, pid, element);
    if (tracked_get(daemon, node->window_id) == NULL) {
        return false;
    }
    return true;
}

void unobserve_window(Daemon *daemon, Node *node)
{
    if (node == NULL || node->ax_ref == NULL) {
        return;
    }
    AXUIElementRef element = (AXUIElementRef)node->ax_ref;
    pid_t pid = 0;
    if (tracked_get_pid(daemon, node->window_id, &pid)) {
        AppObserver *app = find_observer(daemon, pid);
        if (app != NULL && app->observer != NULL) {
            AXObserverRef observer = ax_observer_get_ref(app->observer);
            if (observer != NULL) {
                (void)AXObserverRemoveNotification(observer, element,
                                                   kAXResizedNotification);
                (void)AXObserverRemoveNotification(observer, element,
                                                   kAXMovedNotification);
            }
            ax_unobserve_window_destroyed(observer, element);
        }
    }
    if (daemon->pending_resize_ax != NULL &&
        CFEqual(daemon->pending_resize_ax, element)) {
        cancel_resize_timer(daemon);
    }
    if (daemon->pending_move_ax != NULL &&
        CFEqual(daemon->pending_move_ax, element)) {
        cancel_move_timer(daemon);
    }
    tracked_remove(daemon, node->window_id);
}

void observe_window(Daemon *daemon, uint32_t window_id, pid_t pid,
                           AXUIElementRef element)
{
    if (element == NULL) {
        return;
    }
    if (pid <= 0 && AXUIElementGetPid(element, &pid) != kAXErrorSuccess) {
        return;
    }
    ensure_observer(daemon, pid);
    AppObserver *app = find_observer(daemon, pid);
    if (app == NULL || app->observer == NULL) {
        return;
    }
    tracked_set(daemon, window_id, pid);
    AXObserverRef observer = ax_observer_get_ref(app->observer);
    ax_observe_window_destroyed(observer, element, app->observer);
    if (observer != NULL) {
        (void)AXObserverAddNotification(observer, element,
                                        kAXResizedNotification,
                                        app->observer);
        (void)AXObserverAddNotification(observer, element,
                                        kAXMovedNotification,
                                        app->observer);
    }
}

static bool tracked_window_exists_for_element(Daemon *daemon,
                                               AXUIElementRef element)
{
    if (daemon == NULL || element == NULL) {
        return false;
    }
    if (find_node_by_ax_element(daemon, element, NULL) != NULL) {
        return true;
    }
    return scratchpad_find_by_ax(daemon, element) >= 0;
}

static bool app_focused_window_is_tracked(Daemon *daemon,
                                          AXUIElementRef element, pid_t pid)
{
    if (element != NULL &&
        tracked_window_exists_for_element(daemon, element)) {
        return true;
    }
    CFTypeRef focused_ref = NULL;
    if (element != NULL &&
        ax_copy_attribute_value(element, kAXFocusedWindowAttribute,
                                &focused_ref) == kAXErrorSuccess &&
        focused_ref != NULL) {
        bool found = false;
        if (CFGetTypeID(focused_ref) == AXUIElementGetTypeID()) {
            found = tracked_window_exists_for_element(
                daemon, (AXUIElementRef)focused_ref);
        }
        CFRelease(focused_ref);
        focused_ref = NULL;
        if (found) {
            return true;
        }
    } else if (focused_ref != NULL) {
        CFRelease(focused_ref);
        focused_ref = NULL;
    }
    if (pid <= 0) {
        return false;
    }
    AXUIElementRef app = ax_create_application(pid);
    if (app == NULL) {
        return false;
    }
    AXError err = ax_copy_attribute_value(app, kAXFocusedWindowAttribute,
                                          &focused_ref);
    CFRelease(app);
    bool found = false;
    if (err == kAXErrorSuccess && focused_ref != NULL) {
        if (CFGetTypeID(focused_ref) == AXUIElementGetTypeID()) {
            found = tracked_window_exists_for_element(
                daemon, (AXUIElementRef)focused_ref);
        }
        CFRelease(focused_ref);
    } else if (focused_ref != NULL) {
        CFRelease(focused_ref);
    }
    return found;
}

void unobserve_all_walk(Daemon *daemon, Node *node)
{
    if (node == NULL) {
        return;
    }
    if (!node_is_leaf(node)) {
        unobserve_all_walk(daemon, node->first_child);
        unobserve_all_walk(daemon, node->second_child);
        return;
    }
    unobserve_window(daemon, node);
}

void cancel_pending_focus_desktop_timer(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    if (daemon->pending_focus_desktop_timer != NULL) {
        CFRunLoopTimerInvalidate(daemon->pending_focus_desktop_timer);
        CFRelease(daemon->pending_focus_desktop_timer);
        daemon->pending_focus_desktop_timer = NULL;
    }
    daemon->pending_focus_window_id = 0;
    daemon->pending_focus_desktop = -1;
    daemon->pending_focus_pid = 0;
    daemon->pending_focus_scheduled_at = 0.0;
}

static void cancel_destroy_focus_timer(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    if (daemon->destroy_focus_timer != NULL) {
        CFRunLoopTimerInvalidate(daemon->destroy_focus_timer);
        CFRelease(daemon->destroy_focus_timer);
        daemon->destroy_focus_timer = NULL;
    }
}

void cancel_focus_guard_timers(Daemon *daemon)
{
    cancel_pending_focus_desktop_timer(daemon);
    cancel_destroy_focus_timer(daemon);
}

static void pending_focus_desktop_timer_cb(CFRunLoopTimerRef timer, void *info)
{
    (void)timer;
    Daemon *d = (Daemon *)info;
    if (d == NULL) {
        return;
    }
    CFRunLoopTimerRef old_timer = d->pending_focus_desktop_timer;
    d->pending_focus_desktop_timer = NULL;
    if (old_timer != NULL) {
        CFRunLoopTimerInvalidate(old_timer);
        CFRelease(old_timer);
    }
    uint32_t window_id = d->pending_focus_window_id;
    int desktop_index = d->pending_focus_desktop;
    pid_t pid = d->pending_focus_pid;
    CFAbsoluteTime scheduled_at = d->pending_focus_scheduled_at;
    d->pending_focus_window_id = 0;
    d->pending_focus_desktop = -1;
    d->pending_focus_pid = 0;
    d->pending_focus_scheduled_at = 0.0;

    if (d->shutting_down || window_id == 0 ||
        desktop_index < 0 || desktop_index >= DESKTOP_COUNT) {
        return;
    }

    bool race_destroy =
        d->last_destroy_pid > 0 && d->last_destroy_pid == pid &&
        d->last_destroy_time > scheduled_at;
    int current_desktop = -1;
    Node *node = find_node_anywhere(d, window_id, &current_desktop);
    bool target_ok = node != NULL && current_desktop == desktop_index &&
                     node_is_visible_window(d, node);
    if (race_destroy || !target_ok) {
        ensure_active_focus_after_change(d, window_id);
        return;
    }
    desktop_set_focus(&d->desktops[desktop_index], window_id);
    if (desktop_index != d->active_desktop) {
        switch_desktop(d, desktop_index);
    }
}

bool schedule_pending_focus_desktop_timer(Daemon *d, uint32_t window_id,
                                                 int desktop_index, pid_t pid,
                                                 CFAbsoluteTime now)
{
    if (d == NULL || d->shutting_down) {
        return false;
    }
    cancel_pending_focus_desktop_timer(d);
    d->pending_focus_window_id = window_id;
    d->pending_focus_desktop = desktop_index;
    d->pending_focus_pid = pid;
    d->pending_focus_scheduled_at = now;
    CFRunLoopTimerContext context = {0, d, NULL, NULL, NULL};
    CFRunLoopTimerRef timer =
        CFRunLoopTimerCreate(kCFAllocatorDefault,
                             now + PENDING_FOCUS_DESKTOP_DELAY_SEC,
                             0.0, 0, 0, pending_focus_desktop_timer_cb,
                             &context);
    if (timer == NULL) {
        d->pending_focus_window_id = 0;
        d->pending_focus_desktop = -1;
        d->pending_focus_pid = 0;
        d->pending_focus_scheduled_at = 0.0;
        return false;
    }
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    d->pending_focus_desktop_timer = timer;
    return true;
}

static pid_t systemwide_frontmost_pid(void)
{
    AXUIElementRef system = ax_create_system_wide();
    if (system == NULL) {
        return 0;
    }
    CFTypeRef app_ref = NULL;
    pid_t pid = 0;
    if (ax_copy_attribute_value(system, kAXFocusedApplicationAttribute,
                                &app_ref) == kAXErrorSuccess &&
        app_ref != NULL &&
        CFGetTypeID(app_ref) == AXUIElementGetTypeID()) {
        (void)AXUIElementGetPid((AXUIElementRef)app_ref, &pid);
    }
    if (app_ref != NULL) {
        CFRelease(app_ref);
    }
    CFRelease(system);
    return pid;
}

static void destroy_focus_timer_cb(CFRunLoopTimerRef timer, void *info)
{
    (void)timer;
    Daemon *d = (Daemon *)info;
    if (d == NULL) {
        return;
    }
    CFRunLoopTimerRef old_timer = d->destroy_focus_timer;
    d->destroy_focus_timer = NULL;
    if (old_timer != NULL) {
        CFRunLoopTimerInvalidate(old_timer);
        CFRelease(old_timer);
    }
    if (d->shutting_down || d->last_destroy_pid <= 0 ||
        !active_desktop_has_visible_window(d)) {
        return;
    }
    pid_t front_pid = systemwide_frontmost_pid();
    if (front_pid != d->last_destroy_pid) {
        return;
    }

    bool wrong_focus = true;
    AXUIElementRef app = ax_create_application(front_pid);
    if (app != NULL) {
        CFTypeRef window_ref = NULL;
        if (ax_copy_attribute_value(app, kAXFocusedWindowAttribute,
                                    &window_ref) == kAXErrorSuccess &&
            window_ref != NULL &&
            CFGetTypeID(window_ref) == AXUIElementGetTypeID()) {
            int desktop_index = -1;
            Node *node = find_node_by_ax_element(
                d, (AXUIElementRef)window_ref, &desktop_index);
            if (node != NULL && desktop_index == d->active_desktop &&
                node_is_visible_window(d, node)) {
                wrong_focus = false;
            }
        }
        if (window_ref != NULL) {
            CFRelease(window_ref);
        }
        CFRelease(app);
    }
    if (wrong_focus) {
        ensure_active_focus_after_change(d, 0);
    }
}

static void schedule_destroy_focus_recheck(Daemon *daemon)
{
    if (daemon == NULL || daemon->shutting_down) {
        return;
    }
    cancel_destroy_focus_timer(daemon);
    CFRunLoopTimerContext context = {0, daemon, NULL, NULL, NULL};
    CFRunLoopTimerRef timer =
        CFRunLoopTimerCreate(kCFAllocatorDefault,
                             CFAbsoluteTimeGetCurrent() +
                                 DESTROY_FOCUS_RECHECK_SEC,
                             0.0, 0, 0, destroy_focus_timer_cb, &context);
    if (timer == NULL) {
        return;
    }
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    daemon->destroy_focus_timer = timer;
}

void record_window_destroyed(Daemon *daemon, pid_t pid)
{
    if (daemon == NULL || pid <= 0) {
        return;
    }
    daemon->last_destroy_pid = pid;
    daemon->last_destroy_time = CFAbsoluteTimeGetCurrent();
}

static void cancel_pending_focus_for_destroy(Daemon *daemon, pid_t pid,
                                             uint32_t window_id)
{
    if (daemon == NULL || daemon->pending_focus_desktop_timer == NULL) {
        return;
    }
    bool matches = (pid > 0 && pid == daemon->pending_focus_pid) ||
                   (window_id != 0 &&
                    window_id == daemon->pending_focus_window_id);
    if (!matches) {
        return;
    }
    uint32_t pending_id = daemon->pending_focus_window_id;
    cancel_pending_focus_desktop_timer(daemon);
    ensure_active_focus_after_change(daemon, pending_id);
}

static void daemon_event_callback(AXObserverRef observer, AXUIElementRef element,
                                  CFStringRef notification, void *context)
{
    (void)observer;
    Daemon *daemon = (Daemon *)context;
    if (daemon == NULL || notification == NULL) {
        return;
    }
    if (daemon->is_applying_layout) {
        if (CFEqual(notification, kAXWindowCreatedNotification) ||
            CFEqual(notification, kAXUIElementDestroyedNotification) ||
            CFEqual(notification, kAXWindowMiniaturizedNotification) ||
            CFEqual(notification, kAXWindowDeminiaturizedNotification)) {
            request_retry_sync(daemon, 0.015);
        }
        return;
    }

    if (CFEqual(notification, kAXMovedNotification)) {
        handle_window_moved(daemon, element);
        return;
    }
    if (CFEqual(notification, kAXResizedNotification)) {
        handle_window_resized(daemon, element);
        return;
    }

    if (CFEqual(notification, kAXWindowCreatedNotification)) {
        flush_pending_desktop_switch(daemon);
        if (element == NULL || !sync_created_window(daemon, element)) {
            (void)sync_windows(daemon, false);
        }
    } else if (CFEqual(notification, kAXWindowMiniaturizedNotification) ||
               CFEqual(notification,
                        kAXWindowDeminiaturizedNotification)) {
        (void)sync_windows(daemon, false);
    } else if (CFEqual(notification, kAXUIElementDestroyedNotification)) {
        pid_t destroyed_pid = 0;
        if (element != NULL &&
            AXUIElementGetPid(element, &destroyed_pid) != kAXErrorSuccess) {
            destroyed_pid = 0;
        }
        if (element == NULL) {
            (void)sync_windows(daemon, false);
            if (active_desktop_has_visible_window(daemon)) {
                schedule_destroy_focus_recheck(daemon);
            }
            return;
        }
        int desktop_index = -1;
        Node *node = find_node_by_ax_element(daemon, element, &desktop_index);
        if (node == NULL) {
            int sp_slot = scratchpad_find_by_ax(daemon, element);
            if (sp_slot >= 0) {
                bool was_visible = daemon->scratchpads[sp_slot].visible;
                uint32_t sp_wid = daemon->scratchpads[sp_slot].window_id;
                pid_t sp_pid = daemon->scratchpads[sp_slot].pid > 0
                                   ? daemon->scratchpads[sp_slot].pid
                                   : destroyed_pid;
                parked_ledger_forget_window(daemon, sp_wid, true);
                limbo_remove(&daemon->limbo, sp_wid);
                scratchpad_clear_slot(daemon, sp_slot);
                record_window_destroyed(daemon, sp_pid);
                cancel_pending_focus_for_destroy(daemon, sp_pid, sp_wid);
                if (was_visible) {
                    ensure_active_focus_after_change(daemon, sp_wid);
                }
                return;
            }
            uint32_t destroyed_wid = 0;
            if (ax_get_window_id(element, &destroyed_wid) &&
                destroyed_wid != 0) {
                parked_ledger_forget_window(daemon, destroyed_wid, true);
                limbo_remove(&daemon->limbo, destroyed_wid);
            }
            record_window_destroyed(daemon, destroyed_pid);
            cancel_pending_focus_for_destroy(daemon, destroyed_pid, 0);
            (void)sync_windows(daemon, false);
            if (active_desktop_has_visible_window(daemon)) {
                schedule_destroy_focus_recheck(daemon);
            }
            return;
        }

        pid_t pid = 0;
        if (!tracked_get_pid(daemon, node->window_id, &pid)) {
            if (node->ax_ref != NULL &&
                AXUIElementGetPid((AXUIElementRef)node->ax_ref, &pid) !=
                    kAXErrorSuccess) {
                pid = 0;
            }
        }
        if (pid <= 0) {
            pid = destroyed_pid;
        }
        uint32_t destroyed_window_id = node->window_id;
        record_window_destroyed(daemon, pid);
        parked_ledger_forget_window(daemon, destroyed_window_id, true);
        limbo_remove(&daemon->limbo, destroyed_window_id);
        cancel_pending_focus_for_destroy(daemon, pid, destroyed_window_id);

        bool on_active = desktop_index == daemon->active_desktop;
        bool was_focused =
            daemon->desktops[desktop_index].focused_window_id ==
            destroyed_window_id;
        remove_window_node(daemon, desktop_index, node);
        if (on_active) {
            (void)apply_desktop_frames(daemon, daemon->active_desktop, true);
            if (was_focused) {
                ensure_active_focus_after_change(daemon, destroyed_window_id);
            }
        }
        if (active_desktop_has_visible_window(daemon)) {
            schedule_destroy_focus_recheck(daemon);
        }
    } else if (CFEqual(notification, kAXFocusedWindowChangedNotification)) {
        if (CFAbsoluteTimeGetCurrent() < daemon->ignore_layout_events_until) {
            return;
        }
        pid_t event_pid = 0;
        if (element != NULL &&
            AXUIElementGetPid(element, &event_pid) != kAXErrorSuccess) {
            event_pid = 0;
        }
        update_focus_from_element(daemon, element, event_pid, false);
    } else if (CFEqual(notification, kAXApplicationActivatedNotification)) {
        if (CFAbsoluteTimeGetCurrent() < daemon->ignore_layout_events_until) {
            return;
        }
        pid_t event_pid = 0;
        if (element != NULL &&
            AXUIElementGetPid(element, &event_pid) != kAXErrorSuccess) {
            event_pid = 0;
        }
        update_focus_from_element(daemon, element, event_pid, true);
        bool need_sync = false;
        if (event_pid > 0 && find_observer(daemon, event_pid) == NULL) {
            ensure_observer(daemon, event_pid);
            need_sync = true;
        } else if (!app_focused_window_is_tracked(daemon, element,
                                                  event_pid)) {
            need_sync = true;
        }
        if (need_sync) {
            (void)sync_windows(daemon, false);
        }
    }
}

void cancel_retry_sync_timer(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    if (daemon->retry_sync_timer != NULL) {
        CFRunLoopTimerInvalidate(daemon->retry_sync_timer);
        CFRelease(daemon->retry_sync_timer);
        daemon->retry_sync_timer = NULL;
    }
}

static void request_retry_internal(Daemon *daemon, double delay,
                                   bool layout_needed)
{
    if (daemon == NULL || daemon->shutting_down) {
        return;
    }
    if (daemon->retry_sync_attempts >= MAX_RETRY_SYNC_ATTEMPTS) {
        daemon->retry_needed = daemon->in_retry_sync;
        if (layout_needed && daemon->in_retry_sync) {
            daemon->retry_layout_needed = true;
        }
        return;
    }
    daemon->retry_needed = true;
    if (layout_needed) {
        daemon->retry_layout_needed = true;
    }
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    CFAbsoluteTime fire_date = now + (delay > 0.0 ? delay : 0.0);
    if (daemon->retry_sync_timer != NULL &&
        CFRunLoopTimerIsValid(daemon->retry_sync_timer)) {
        CFAbsoluteTime current_fire =
            CFRunLoopTimerGetNextFireDate(daemon->retry_sync_timer);
        if (current_fire > fire_date) {
            CFRunLoopTimerSetNextFireDate(daemon->retry_sync_timer, fire_date);
        }
        return;
    }
    if (daemon->retry_sync_timer != NULL) {
        CFRunLoopTimerInvalidate(daemon->retry_sync_timer);
        CFRelease(daemon->retry_sync_timer);
        daemon->retry_sync_timer = NULL;
    }
    CFRunLoopTimerContext context = {0, daemon, NULL, NULL, NULL};
    CFRunLoopTimerRef timer =
        CFRunLoopTimerCreate(kCFAllocatorDefault, fire_date, 0.0, 0, 0,
                             retry_sync_timer_cb, &context);
    if (timer == NULL) {
        return;
    }
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    daemon->retry_sync_timer = timer;
}

void request_retry_sync(Daemon *daemon, double delay)
{
    request_retry_internal(daemon, delay, false);
}

void request_retry_layout(Daemon *daemon, double delay)
{
    request_retry_internal(daemon, delay, true);
}

static void retry_sync_timer_cb(CFRunLoopTimerRef timer, void *info)
{
    (void)timer;
    Daemon *d = (Daemon *)info;
    if (d == NULL) {
        return;
    }
    CFRunLoopTimerRef old_timer = d->retry_sync_timer;
    d->retry_sync_timer = NULL;
    if (old_timer != NULL) {
        CFRunLoopTimerInvalidate(old_timer);
        CFRelease(old_timer);
    }
    if (d->shutting_down) {
        d->retry_needed = false;
        d->retry_layout_needed = false;
        return;
    }
    if (daemon_display_unavailable(d)) {
        d->retry_needed = false;
        d->retry_layout_needed = false;
        return;
    }
    if (ax_pending_eui_restore_count() > 0) {
        (void)ax_flush_pending_eui_restores();
    }
    bool run_layout = d->retry_layout_needed;
    d->retry_sync_attempts++;
    d->in_retry_sync = true;
    d->retry_needed = false;
    d->retry_layout_needed = false;

    bool sync_ran = sync_windows(d, false);
    bool ok = true;
    if (!sync_ran) {
        d->retry_needed = true;
        if (run_layout) {
            d->retry_layout_needed = true;
        }
    } else if (run_layout) {
        if (!d->last_sync_changed) {
            ok = apply_desktop_frames(d, d->active_desktop, true);
        }
        for (int i = 0; i < DESKTOP_COUNT; i++) {
            if (i == d->active_desktop) {
                continue;
            }
            if (!repark_inactive_desktop_walk(d,
                                              d->desktops[i].tree.root)) {
                ok = false;
            }
        }
    }
    d->in_retry_sync = false;
    if (!sync_ran) {
        scratchpad_process_pending(d);
    }

    if (d->retry_needed || !ok) {
        d->retry_needed = true;
        if (!ok) {
            d->retry_layout_needed = true;
        }
        if (d->retry_sync_attempts < MAX_RETRY_SYNC_ATTEMPTS) {
            double delay = retry_backoff_delay(d->retry_sync_attempts);
            if (d->retry_layout_needed) {
                request_retry_layout(d, delay);
            } else {
                request_retry_sync(d, delay);
            }
        } else {
            d->retry_needed = false;
            d->retry_layout_needed = false;
            cancel_retry_sync_timer(d);
        }
    } else {
        d->retry_needed = false;
        d->retry_layout_needed = false;
        d->retry_sync_attempts = 0;
        cancel_retry_sync_timer(d);
    }
}

static uint32_t g_last_scan_ids[MAX_LIVE_WINDOWS];
static size_t g_last_scan_count = 0;
static bool g_have_last_scan = false;

static void scan_timer_callback(CFRunLoopTimerRef timer, void *info)
{
    (void)timer;
    Daemon *daemon = (Daemon *)info;
    if (daemon == NULL || !daemon->running) {
        return;
    }
    if (ax_pending_eui_restore_count() > 0) {
        (void)ax_flush_pending_eui_restores();
    }
    if (daemon->restore_fsm.phase == RESTORE_WAITING_DISPLAY) {
        restore_on_display_available(daemon);
    }
    if (restore_fsm_is_claiming(&daemon->restore_fsm) ||
        daemon->retry_needed || daemon->syncing ||
        daemon->is_applying_layout) {
        g_have_last_scan = false;
        (void)sync_windows(daemon, false);
        return;
    }
    uint32_t cur_ids[MAX_LIVE_WINDOWS];
    size_t cur_count = 0;
    if (ax_collect_manageable_window_ids(cur_ids, MAX_LIVE_WINDOWS,
                                         &cur_count)) {
        if (g_have_last_scan && cur_count == g_last_scan_count &&
            (cur_count == 0 ||
             memcmp(cur_ids, g_last_scan_ids,
                    cur_count * sizeof(cur_ids[0])) == 0)) {
            return;
        }
        (void)sync_windows(daemon, false);
        if (!daemon->retry_needed &&
            !restore_fsm_is_claiming(&daemon->restore_fsm)) {
            memcpy(g_last_scan_ids, cur_ids, cur_count * sizeof(cur_ids[0]));
            g_last_scan_count = cur_count;
            g_have_last_scan = true;
        } else {
            g_have_last_scan = false;
        }
        return;
    }
    g_have_last_scan = false;
    (void)sync_windows(daemon, false);
}

bool setup_scan_timer(Daemon *daemon)
{
    CFRunLoopTimerContext context = {0, daemon, NULL, NULL, NULL};
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(kCFAllocatorDefault,
                                                   CFAbsoluteTimeGetCurrent() + SCAN_INTERVAL_SECONDS,
                                                   SCAN_INTERVAL_SECONDS,
                                                   0,
                                                   0,
                                                   scan_timer_callback,
                                                   &context);
    if (timer == NULL) {
        return false;
    }
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    daemon->scan_timer = timer;
    return true;
}

void cleanup_scan_timer(Daemon *daemon)
{
    launch_watch_clear_all();
    if (daemon->scan_timer != NULL) {
        CFRunLoopTimerInvalidate(daemon->scan_timer);
        CFRelease(daemon->scan_timer);
        daemon->scan_timer = NULL;
    }
}

void cancel_display_reconfig_timer(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    if (daemon->display_reconfig_timer != NULL) {
        CFRunLoopTimerInvalidate(daemon->display_reconfig_timer);
        CFRelease(daemon->display_reconfig_timer);
        daemon->display_reconfig_timer = NULL;
    }
}

static void display_reconfig_timer_cb(CFRunLoopTimerRef timer, void *info)
{
    Daemon *daemon = (Daemon *)info;
    if (daemon != NULL && daemon->display_reconfig_timer == timer) {
        daemon->display_reconfig_timer = NULL;
    }
    CFRunLoopTimerInvalidate(timer);
    CFRelease(timer);
    if (daemon == NULL || daemon->shutting_down) {
        return;
    }
    reconfigure_displays(daemon);
}

static void schedule_display_reconfig(Daemon *daemon)
{
    if (daemon == NULL || daemon->shutting_down) {
        return;
    }
    CFAbsoluteTime fire_date =
        CFAbsoluteTimeGetCurrent() + DISPLAY_RECONFIG_DEBOUNCE_SEC;
    if (daemon->display_reconfig_timer != NULL &&
        CFRunLoopTimerIsValid(daemon->display_reconfig_timer)) {
        CFRunLoopTimerSetNextFireDate(daemon->display_reconfig_timer, fire_date);
        return;
    }
    cancel_display_reconfig_timer(daemon);
    CFRunLoopTimerContext context = {0, daemon, NULL, NULL, NULL};
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
        kCFAllocatorDefault, fire_date, 0.0, 0, 0,
        display_reconfig_timer_cb, &context);
    if (timer == NULL) {
        reconfigure_displays(daemon);
        return;
    }
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    daemon->display_reconfig_timer = timer;
}

void display_reconfig_callback(CGDirectDisplayID display,
                                      CGDisplayChangeSummaryFlags flags,
                                      void *user_info)
{
    (void)display;
    Daemon *daemon = (Daemon *)user_info;
    if (daemon == NULL || daemon->shutting_down ||
        (flags & kCGDisplayBeginConfigurationFlag)) {
        return;
    }
    CGDisplayChangeSummaryFlags relevant =
        kCGDisplayAddFlag | kCGDisplayRemoveFlag | kCGDisplayMovedFlag |
        kCGDisplaySetMainFlag | kCGDisplaySetModeFlag |
        kCGDisplayEnabledFlag | kCGDisplayDisabledFlag |
        kCGDisplayMirrorFlag | kCGDisplayUnMirrorFlag |
        kCGDisplayDesktopShapeChangedFlag;
    if (flags != 0 && (flags & relevant) == 0) {
        return;
    }
    schedule_display_reconfig(daemon);
}

void cancel_restore_timer(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    if (daemon->restore_timer != NULL) {
        CFRunLoopTimerInvalidate(daemon->restore_timer);
        CFRelease(daemon->restore_timer);
        daemon->restore_timer = NULL;
    }
}

static void restore_timer_cb(CFRunLoopTimerRef timer, void *info)
{
    Daemon *d = (Daemon *)info;
    if (d == NULL) {
        return;
    }
    if (d->restore_timer == timer) {
        d->restore_timer = NULL;
        CFRunLoopTimerInvalidate(timer);
        CFRelease(timer);
    }
    if (d->shutting_down) {
        restore_fsm_force_done(&d->restore_fsm);
        d->restoring_state = false;
        return;
    }
    if (!restore_fsm_is_active(&d->restore_fsm)) {
        return;
    }
    double now = CFAbsoluteTimeGetCurrent();
    if (d->restore_fsm.phase == RESTORE_WAITING_DISPLAY &&
        !daemon_display_unavailable(d)) {
        if (restore_fsm_on_display_ready(&d->restore_fsm, now)) {
            d->restoring_state = true;
            bool ran = sync_windows(d, true);
            if (!ran && restore_fsm_is_claiming(&d->restore_fsm)) {
                restore_schedule_timer(d);
            }
            return;
        }
    }
    bool phase_changed = restore_fsm_tick(&d->restore_fsm, now);
    d->restoring_state = restore_fsm_is_claiming(&d->restore_fsm);
    if (phase_changed || !restore_fsm_is_active(&d->restore_fsm)) {
        restore_on_transition_done(d);
    } else {
        restore_schedule_timer(d);
    }
}

void restore_schedule_timer(Daemon *daemon)
{
    if (daemon == NULL || daemon->shutting_down) {
        return;
    }
    if (!restore_fsm_is_active(&daemon->restore_fsm)) {
        cancel_restore_timer(daemon);
        return;
    }
    double deadline = 0.0;
    if (!restore_fsm_next_deadline(&daemon->restore_fsm, &deadline)) {
        cancel_restore_timer(daemon);
        return;
    }
    if (daemon->restore_timer != NULL &&
        CFRunLoopTimerIsValid(daemon->restore_timer)) {
        CFRunLoopTimerSetNextFireDate(daemon->restore_timer, deadline);
        return;
    }
    cancel_restore_timer(daemon);
    CFRunLoopTimerContext context = {0, daemon, NULL, NULL, NULL};
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
        kCFAllocatorDefault, deadline, 0.0, 0, 0,
        restore_timer_cb, &context);
    if (timer == NULL) {
        restore_fsm_force_done(&daemon->restore_fsm);
        restore_on_transition_done(daemon);
        return;
    }
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    daemon->restore_timer = timer;
}

void restore_on_display_available(Daemon *daemon)
{
    if (daemon == NULL || daemon->shutting_down) {
        return;
    }
    if (daemon->restore_fsm.phase != RESTORE_WAITING_DISPLAY) {
        return;
    }
    if (daemon_display_unavailable(daemon)) {
        return;
    }
    double now = CFAbsoluteTimeGetCurrent();
    if (!restore_fsm_on_display_ready(&daemon->restore_fsm, now)) {
        return;
    }
    daemon->restoring_state = true;
    bool ran = sync_windows(daemon, true);
    if (!ran && restore_fsm_is_claiming(&daemon->restore_fsm)) {
        restore_schedule_timer(daemon);
    }
}

void restore_on_transition_done(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    cancel_restore_timer(daemon);
    daemon->restoring_state = false;
    state_clear_saved_windows();
    if (!daemon->shutting_down) {
        state_save(daemon);
    }
}

static double abs_double(double v)
{
    return v < 0.0 ? -v : v;
}

static bool point_in_rect(double x, double y, TreeRect r)
{
    return r.width > 0.0 && r.height > 0.0 &&
           x >= r.x && x < r.x + r.width &&
           y >= r.y && y < r.y + r.height;
}

static Node *find_leaf_at_point_walk(Node *node, double x, double y,
                                     bool want_floating)
{
    if (node == NULL) {
        return NULL;
    }
    if (!node_is_leaf(node)) {
        Node *found = find_leaf_at_point_walk(node->first_child, x, y,
                                              want_floating);
        if (found != NULL) {
            return found;
        }
        return find_leaf_at_point_walk(node->second_child, x, y, want_floating);
    }
    if (node->hidden || node->floating != want_floating) {
        return NULL;
    }
    return point_in_rect(x, y, node->rect) ? node : NULL;
}

static void ffm_timer_cb(CFRunLoopTimerRef timer, void *info)
{
    (void)timer;
    Daemon *daemon = (Daemon *)info;
    if (daemon == NULL || !daemon->focus_follows_mouse ||
        daemon->shutting_down || daemon->is_applying_layout ||
        daemon->syncing || daemon->switch_pending) {
        return;
    }

    CGEventRef ev = CGEventCreate(NULL);
    if (ev == NULL) {
        return;
    }
    CGPoint pt = CGEventGetLocation(ev);
    CFRelease(ev);

    if (!daemon->ffm_has_last_pos) {
        daemon->ffm_last_x = pt.x;
        daemon->ffm_last_y = pt.y;
        daemon->ffm_has_last_pos = true;
        return;
    }
    if (abs_double(pt.x - daemon->ffm_last_x) < 2.0 &&
        abs_double(pt.y - daemon->ffm_last_y) < 2.0) {
        return;
    }
    daemon->ffm_last_x = pt.x;
    daemon->ffm_last_y = pt.y;

    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (now < daemon->ignore_layout_events_until ||
        now < daemon->self_apply_guard_until) {
        return;
    }

    if (CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState,
                                 kCGMouseButtonLeft) ||
        CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState,
                                 kCGMouseButtonRight) ||
        CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState,
                                 kCGMouseButtonCenter)) {
        return;
    }

    if (!point_in_rect(pt.x, pt.y, daemon->screen_rect)) {
        return;
    }

    Desktop *desktop = &daemon->desktops[daemon->active_desktop];
    double top_guard = desktop->tree.top_padding > 24.0
                           ? desktop->tree.top_padding
                           : 24.0;
    if (pt.y < daemon->screen_rect.y + top_guard) {
        return;
    }

    if (desktop->fullscreen_window_id != 0) {
        return;
    }

    for (int s = 0; s < SCRATCHPAD_SLOTS; s++) {
        ScratchpadSlot *sp = &daemon->scratchpads[s];
        if (sp->window_id != 0 && sp->visible &&
            point_in_rect(pt.x, pt.y, sp->frame)) {
            return;
        }
    }

    Node *hit = find_leaf_at_point_walk(desktop->tree.root, pt.x, pt.y, true);
    if (hit == NULL) {
        hit = find_leaf_at_point_walk(desktop->tree.root, pt.x, pt.y, false);
    }
    if (hit == NULL || hit->ax_ref == NULL ||
        hit->window_id == desktop->focused_window_id) {
        return;
    }
    if (ax_window_is_minimized((AXUIElementRef)hit->ax_ref)) {
        return;
    }

    desktop_set_focus(desktop, hit->window_id);
    focus_window(daemon, (AXUIElementRef)hit->ax_ref);
}

void cancel_ffm_timer(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    if (daemon->ffm_timer != NULL) {
        CFRunLoopTimerInvalidate(daemon->ffm_timer);
        CFRelease(daemon->ffm_timer);
        daemon->ffm_timer = NULL;
    }
}

void sync_ffm_timer(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    if (!daemon->focus_follows_mouse || daemon->shutting_down) {
        cancel_ffm_timer(daemon);
        daemon->ffm_has_last_pos = false;
        return;
    }
    if (daemon->ffm_timer != NULL && CFRunLoopTimerIsValid(daemon->ffm_timer)) {
        return;
    }
    cancel_ffm_timer(daemon);
    daemon->ffm_has_last_pos = false;
    CFRunLoopTimerContext context = {0, daemon, NULL, NULL, NULL};
    CFAbsoluteTime start = CFAbsoluteTimeGetCurrent() + FFM_POLL_INTERVAL_SEC;
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
        kCFAllocatorDefault, start, FFM_POLL_INTERVAL_SEC, 0, 0,
        ffm_timer_cb, &context);
    if (timer != NULL) {
        CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
        daemon->ffm_timer = timer;
    }
}
