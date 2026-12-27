#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ApplicationServices/ApplicationServices.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include "ax.h"
#include "tree.h"
#include "workspace.h"

#define DESKTOP_COUNT 9
#define SCAN_INTERVAL_SECONDS 2.5
#define COMMAND_MAX 512
#define RESPONSE_MAX 1024
#define DEFAULT_TOP_PADDING 38.0
#define MAX_LIVE_WINDOWS 1024
#define MAX_TRACKED MAX_LIVE_WINDOWS
#define MAX_TRACKED_TABLE (MAX_LIVE_WINDOWS + SCRATCHPAD_SLOTS * 2)
#define MAX_RATIO_SNAPSHOT 64
#define LAYOUT_EVENT_COOLDOWN_SEC 0.25
#define SELF_APPLY_GUARD_SEC 0.15
#define RESIZE_SYNC_DEBOUNCE_SEC 0.090
#define MOVE_SNAP_DEBOUNCE_SEC 0.140
#define MOVE_MOUSE_POLL_SEC 0.060
#define MOVE_SNAP_TOLERANCE_PX 6.0
#define MOVE_WARN_COOLDOWN_SEC 3.0
#define CMD_W_GUARD_SEC 0.700
#define PENDING_FOCUS_DESKTOP_DELAY_SEC 0.080
#define DESTROY_FOCUS_RECHECK_SEC 0.120
#define RETRY_SYNC_DELAY_SEC 1.10
#define WAKE_GRACE_SEC 2.5
#define FAST_RETRY_SYNC_DELAY_SEC 0.04
#define RETRY_UNKNOWN_SUBROLE_DELAY_SEC 0.50
#define MAX_RETRY_SYNC_ATTEMPTS 6
#define MAX_WINDOW_RULES 64
#define MIN_SIZE_OVERFLOW_PX 24.0
#define WARNING_PASSIVE_INTERVAL_SEC 2.0
#define DESKTOP_SWITCH_COALESCE_SEC 0.040
#define DESKTOP_SWITCH_COOLDOWN_SEC 0.060
#define SCRATCHPAD_SLOTS 9
#define DISPLAY_RECONFIG_DEBOUNCE_SEC 0.250
#define FFM_POLL_INTERVAL_SEC 0.080

typedef struct {
    uint32_t window_id;
    pid_t pid;
    AXUIElementRef ax_ref;
    bool visible;
    bool has_frame;
    TreeRect frame;
} ScratchpadSlot;

typedef enum {
    RULE_STATE_NONE = 0,
    RULE_STATE_TILED,
    RULE_STATE_FLOATING,
    RULE_STATE_IGNORE
} RuleState;

typedef struct {
    char target[128];
    char title_substr[128];
    RuleState state;
    int desktop; /* 0..8 or -1 */
} WindowRule;

typedef struct {
    Tree tree;
    uint32_t focused_window_id;
    uint32_t last_focused_window_id;
    uint32_t fullscreen_window_id;
    bool has_preselect;
    Direction preselect_dir;
    uint32_t preselect_window_id;
} Desktop;

typedef struct {
    pid_t pid;
    AxObserverHandle *observer;
} AppObserver;

typedef struct {
    uint32_t window_id;
    pid_t pid;
    bool is_hidden;
    bool has_saved_frame;
    TreeRect saved_frame;
} TrackedWindow;

typedef struct {
    pid_t pid;
    int desktop; /* 0..DESKTOP_COUNT-1 */
    bool floating;
    bool has_saved_frame;
    bool used;
    double stack_weight;
    TreeRect saved_frame;
    char app_id[128];
    char title[256];
} SavedWindow;

typedef struct {
    Node *node;
    double ratio;
} RatioSnapshotEntry;

typedef struct {
    RatioSnapshotEntry entries[MAX_RATIO_SNAPSHOT];
    size_t count;
} RatioSnapshot;

static SavedWindow g_saved_windows[MAX_TRACKED];
static size_t g_saved_window_count = 0;

typedef struct Daemon {
    Desktop desktops[DESKTOP_COUNT];
    int active_desktop;
    int last_desktop;
    int applied_desktop;
    bool switch_pending;
    CFAbsoluteTime last_apply_time;
    CFRunLoopTimerRef switch_timer;
    AxParkConfig park_cfg;
    TreeRect screen_rect;
    double screen_max_x;
    double screen_max_y;
    bool main_display_is_builtin;
    double top_padding_default;
    bool has_top_padding_builtin;
    double top_padding_builtin;
    bool has_top_padding_external;
    double top_padding_external;
    CFRunLoopTimerRef display_reconfig_timer;
    bool focus_follows_mouse;
    CFRunLoopTimerRef ffm_timer;
    bool ffm_has_last_pos;
    double ffm_last_x;
    double ffm_last_y;
    double config_split_ratio;
    TreeLayoutMode layout_mode;
    double master_ratio;
    CFAbsoluteTime ignore_layout_events_until;
    CFAbsoluteTime last_warn_time;

    CFAbsoluteTime self_apply_guard_until;
    CFRunLoopTimerRef resize_sync_timer;
    AXUIElementRef pending_resize_ax;
    CFAbsoluteTime last_move_warn_time;
    CFRunLoopTimerRef move_sync_timer;
    AXUIElementRef pending_move_ax;
    CFRunLoopTimerRef rc_timer;
    bool shutting_down;
    bool restoring_state;
    pid_t last_destroy_pid;
    CFAbsoluteTime last_destroy_time;

    CFRunLoopTimerRef retry_sync_timer;
    int retry_sync_attempts;
    bool retry_needed;
    bool in_retry_sync;
    bool system_asleep;
    bool screen_locked;
    CFAbsoluteTime wake_grace_until;

    CFRunLoopTimerRef pending_focus_desktop_timer;
    uint32_t pending_focus_window_id;
    int pending_focus_desktop;
    pid_t pending_focus_pid;
    CFAbsoluteTime pending_focus_scheduled_at;

    CFRunLoopTimerRef destroy_focus_timer;

    WindowRule rules[MAX_WINDOW_RULES];
    size_t rule_count;
    uint32_t ignored_windows[MAX_LIVE_WINDOWS];
    size_t ignored_count;

    AppObserver *observers;
    size_t observer_count;
    size_t observer_capacity;

    TrackedWindow *tracked;
    size_t tracked_count;
    size_t tracked_capacity;

    CFSocketRef server_socket;
    CFRunLoopSourceRef server_source;
    CFRunLoopTimerRef scan_timer;
    CFSocketRef signal_socket;
    CFRunLoopSourceRef signal_source;
    bool running;
    bool syncing;
    bool is_applying_layout;

    ScratchpadSlot scratchpads[SCRATCHPAD_SLOTS];

    int subscribers[8];
    char last_status[128];
} Daemon;

typedef struct {
    uint32_t window_id;
    TreeRect rect;
} SavedFloat;

typedef struct {
    SavedFloat *items;
    size_t count;
    size_t capacity;
} FloatSnapshot;

typedef struct {
    uint32_t *items;
    size_t count;
    size_t capacity;
} WindowIdList;

static int g_signal_pipe[2] = {-1, -1};
static volatile sig_atomic_t g_signal_write_fd = -1;

static void state_save(Daemon *d);
static void state_load(Daemon *d);
static void cancel_resize_timer(Daemon *d);
static void cancel_move_timer(Daemon *d);
static void load_default_rules(Daemon *daemon);
static void schedule_bspmrc_launch(Daemon *d);
static bool bspmrc_is_executable(void);
static int scratchpad_find_by_window_id(const Daemon *daemon, uint32_t window_id);
static int scratchpad_find_by_ax(const Daemon *daemon, AXUIElementRef element);
static void scratchpad_clear_slot(Daemon *daemon, int slot);
static bool scratchpad_park_slot(Daemon *daemon, int slot);
static bool scratchpad_show_slot(Daemon *daemon, int slot);
static void scratchpad_on_display_reconfig(Daemon *daemon);
static void scratchpad_restore_all_visible(Daemon *daemon);
static double effective_top_padding(const Daemon *daemon);
static void apply_effective_top_padding(Daemon *daemon);
static void cancel_display_reconfig_timer(Daemon *daemon);
static void schedule_display_reconfig(Daemon *daemon);
static void cancel_ffm_timer(Daemon *daemon);
static void sync_ffm_timer(Daemon *daemon);
static void handle_window_resized(Daemon *daemon, AXUIElementRef element);
static void handle_window_moved(Daemon *daemon, AXUIElementRef element);
static void ensure_active_focus_after_change(Daemon *daemon,
                                             uint32_t previous_focus_id);
static void record_window_destroyed(Daemon *daemon, pid_t pid);
static void request_retry_sync(Daemon *daemon, double delay);
static void cancel_retry_sync_timer(Daemon *daemon);
static void cancel_pending_focus_desktop_timer(Daemon *daemon);
static void cancel_destroy_focus_timer(Daemon *daemon);
static void schedule_destroy_focus_recheck(Daemon *daemon);
static bool node_is_visible_window(Daemon *daemon, Node *node);
static bool active_desktop_has_visible_window(Daemon *daemon);
static bool sync_windows(Daemon *daemon, bool initial);
static void update_focus_from_element(Daemon *daemon, AXUIElementRef element,
                                      pid_t event_pid, bool is_app_activation);

static size_t count_desktop_windows(const Node *node)
{
    if (node == NULL) {
        return 0;
    }
    if (node_is_leaf(node)) {
        return 1;
    }
    return count_desktop_windows(node->first_child) +
           count_desktop_windows(node->second_child);
}

static size_t count_tiling_leaves(const Node *node)
{
    if (node == NULL) {
        return 0;
    }
    if (node_is_leaf(node)) {
        return node->floating ? 0 : 1;
    }
    return count_tiling_leaves(node->first_child) +
           count_tiling_leaves(node->second_child);
}

static void format_status_line(Daemon *d, char *buf, size_t cap)
{
    if (buf == NULL || cap == 0) {
        return;
    }
    int written = snprintf(buf, cap, "%d %s",
                           d->active_desktop + 1,
                           d->layout_mode == TREE_LAYOUT_MASTER_STACK ? "master" : "bsp");
    if (written < 0) {
        buf[0] = '\0';
        return;
    }
    size_t used = (size_t)written < cap ? (size_t)written : cap - 1;
    for (int i = 0; i < DESKTOP_COUNT && used + 1 < cap; i++) {
        size_t windows = count_desktop_windows(d->desktops[i].tree.root);
        if (windows == 0 && i != d->active_desktop) {
            continue;
        }
        int chunk = snprintf(buf + used, cap - used, " %d:%zu", i + 1, windows);
        if (chunk < 0) {
            break;
        }
        if ((size_t)chunk >= cap - used) {
            used = cap - 1;
            break;
        }
        used += (size_t)chunk;
    }
    if (used + 1 < cap) {
        buf[used++] = '\n';
        buf[used] = '\0';
    } else {
        buf[cap - 1] = '\0';
    }
}

static void broadcast_status(Daemon *d)
{
    if (d == NULL) {
        return;
    }
    char buf[128];
    format_status_line(d, buf, sizeof(buf));
    if (strcmp(buf, d->last_status) == 0) {
        return;
    }
    snprintf(d->last_status, sizeof(d->last_status), "%s", buf);
    size_t length = strlen(buf);
    for (size_t i = 0; i < 8; i++) {
        int fd = d->subscribers[i];
        if (fd < 0) {
            continue;
        }
        ssize_t sent = write(fd, buf, length);
        if (sent <= 0 || (size_t)sent != length) {
            close(fd);
            d->subscribers[i] = -1;
        }
    }
}

static void snapshot_init(FloatSnapshot *snapshot)
{
    snapshot->items = NULL;
    snapshot->count = 0;
    snapshot->capacity = 0;
}

static void snapshot_free(FloatSnapshot *snapshot)
{
    free(snapshot->items);
    snapshot->items = NULL;
    snapshot->count = 0;
    snapshot->capacity = 0;
}

static void capture_floating_walk(const Node *node, FloatSnapshot *snapshot)
{
    if (node == NULL) {
        return;
    }
    if (!node_is_leaf(node)) {
        capture_floating_walk(node->first_child, snapshot);
        capture_floating_walk(node->second_child, snapshot);
        return;
    }
    if (!node->floating) {
        return;
    }
    if (snapshot->count == snapshot->capacity) {
        size_t new_capacity = snapshot->capacity == 0 ? 8 : snapshot->capacity * 2;
        SavedFloat *grown = realloc(snapshot->items, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            return;
        }
        snapshot->items = grown;
        snapshot->capacity = new_capacity;
    }
    snapshot->items[snapshot->count].window_id = node->window_id;
    snapshot->items[snapshot->count].rect = node->rect;
    snapshot->count++;
}

static void capture_floating(const Tree *tree, FloatSnapshot *snapshot)
{
    capture_floating_walk(tree->root, snapshot);
}

static void restore_floating(Tree *tree, const FloatSnapshot *snapshot)
{
    for (size_t i = 0; i < snapshot->count; i++) {
        Node *node = tree_find_window(tree, snapshot->items[i].window_id);
        if (node != NULL && node->floating) {
            node->rect = snapshot->items[i].rect;
        }
    }
}

static void layout_tree_for_daemon(Daemon *daemon, Tree *tree)
{
    if (daemon->layout_mode == TREE_LAYOUT_MASTER_STACK) {
        tree_layout_master_stack(tree->root, tree->bounds, tree->window_gap,
                                 tree->top_padding, daemon->master_ratio);
    } else {
        tree_layout(tree);
    }
}

static void layout_tree_preserve(Daemon *daemon, Tree *tree)
{
    FloatSnapshot snapshot;
    snapshot_init(&snapshot);
    capture_floating(tree, &snapshot);
    layout_tree_for_daemon(daemon, tree);
    restore_floating(tree, &snapshot);
    snapshot_free(&snapshot);
}

static void release_node_refs(Node *node)
{
    if (node == NULL) {
        return;
    }
    if (node_is_leaf(node)) {
        if (node->ax_ref != NULL) {
            CFRelease(node->ax_ref);
            node->ax_ref = NULL;
        }
        return;
    }
    release_node_refs(node->first_child);
    release_node_refs(node->second_child);
}

static Node *first_leaf(Node *node)
{
    if (node == NULL) {
        return NULL;
    }
    if (node_is_leaf(node)) {
        return node;
    }
    Node *found = first_leaf(node->first_child);
    return found != NULL ? found : first_leaf(node->second_child);
}

static Node *first_tiling_leaf(Node *node)
{
    if (node == NULL) {
        return NULL;
    }
    if (node_is_leaf(node)) {
        return node->floating ? NULL : node;
    }
    Node *found = first_tiling_leaf(node->first_child);
    return found != NULL ? found : first_tiling_leaf(node->second_child);
}

static Node *desktop_insert_target(Desktop *desktop)
{
    if (desktop->tree.root == NULL) {
        return NULL;
    }
    if (desktop->focused_window_id != 0) {
        Node *focused = tree_find_window(&desktop->tree, desktop->focused_window_id);
        if (focused != NULL && node_is_leaf(focused) && !focused->floating) {
            return focused;
        }
    }
    Node *tiling = first_tiling_leaf(desktop->tree.root);
    if (tiling != NULL) {
        return tiling;
    }
    return first_leaf(desktop->tree.root);
}

static void desktop_set_focus(Desktop *desktop, uint32_t window_id)
{
    if (desktop == NULL) {
        return;
    }
    if (desktop->focused_window_id != 0 &&
        desktop->focused_window_id != window_id) {
        desktop->last_focused_window_id = desktop->focused_window_id;
    }
    desktop->focused_window_id = window_id;
}

static Node *desktop_focused_node(Desktop *desktop)
{
    if (desktop->focused_window_id != 0) {
        Node *focused = tree_find_window(&desktop->tree, desktop->focused_window_id);
        if (focused != NULL && node_is_leaf(focused)) {
            return focused;
        }
    }
    Node *fallback = tree_biggest(&desktop->tree);
    desktop_set_focus(desktop, fallback != NULL ? fallback->window_id : 0);
    return fallback;
}

static double effective_top_padding(const Daemon *daemon)
{
    if (daemon == NULL) {
        return DEFAULT_TOP_PADDING;
    }
    if (daemon->main_display_is_builtin && daemon->has_top_padding_builtin) {
        return daemon->top_padding_builtin;
    }
    if (!daemon->main_display_is_builtin && daemon->has_top_padding_external) {
        return daemon->top_padding_external;
    }
    return daemon->top_padding_default;
}

static void apply_effective_top_padding(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    double pad = effective_top_padding(daemon);
    if (pad < 0.0) {
        pad = 0.0;
    }
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        daemon->desktops[i].tree.top_padding = pad;
    }
}

static void update_screen_bounds(Daemon *daemon)
{
    CGDirectDisplayID main_id = CGMainDisplayID();
    CGRect bounds = CGDisplayBounds(main_id);
    daemon->main_display_is_builtin = CGDisplayIsBuiltin(main_id) != 0;
    daemon->screen_rect.x = bounds.origin.x;
    daemon->screen_rect.y = bounds.origin.y;
    daemon->screen_rect.width = bounds.size.width;
    daemon->screen_rect.height = bounds.size.height;
    daemon->screen_max_x = bounds.origin.x + bounds.size.width;
    daemon->screen_max_y = bounds.origin.y + bounds.size.height;
}

static Node *find_node_anywhere(Daemon *daemon, uint32_t window_id, int *desktop_index)
{
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        Node *node = tree_find_window(&daemon->desktops[i].tree, window_id);
        if (node != NULL) {
            if (desktop_index != NULL) {
                *desktop_index = i;
            }
            return node;
        }
    }
    return NULL;
}

static AppObserver *find_observer(Daemon *daemon, pid_t pid);
static void ensure_observer(Daemon *daemon, pid_t pid);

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

static bool daemon_display_unavailable(const Daemon *daemon)
{
    if (daemon == NULL) {
        return true;
    }
    return daemon->system_asleep || daemon->screen_locked ||
           CGDisplayIsAsleep(CGMainDisplayID());
}

static void ws_on_app_launch(pid_t pid, void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL || daemon->shutting_down || pid <= 0) {
        return;
    }
    ensure_observer(daemon, pid);
    if (!daemon_display_unavailable(daemon)) {
        request_retry_sync(daemon, FAST_RETRY_SYNC_DELAY_SEC);
    }
}

static void ws_on_app_activate(pid_t pid, void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL || daemon->shutting_down || pid <= 0) {
        return;
    }
    if (find_observer(daemon, pid) == NULL) {
        ensure_observer(daemon, pid);
        if (!daemon_display_unavailable(daemon)) {
            request_retry_sync(daemon, 0.03);
        }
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

static void ws_on_app_hide(pid_t pid, void *ctx)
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

static void ws_on_app_unhide(pid_t pid, void *ctx)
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

static void ws_on_sleep(void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL) {
        return;
    }
    daemon->system_asleep = true;
    cancel_retry_sync_timer(daemon);
}

static void ws_on_wake(void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL) {
        return;
    }
    daemon->system_asleep = false;
    daemon->wake_grace_until = CFAbsoluteTimeGetCurrent() + WAKE_GRACE_SEC;
    if (!daemon->screen_locked) {
        schedule_display_reconfig(daemon);
        request_retry_sync(daemon, 0.35);
    }
}

static void ws_on_screen_lock(void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL) {
        return;
    }
    daemon->screen_locked = true;
    cancel_retry_sync_timer(daemon);
}

static void ws_on_screen_unlock(void *ctx)
{
    Daemon *daemon = (Daemon *)ctx;
    if (daemon == NULL) {
        return;
    }
    daemon->screen_locked = false;
    daemon->wake_grace_until = CFAbsoluteTimeGetCurrent() + WAKE_GRACE_SEC;
    if (!daemon->system_asleep) {
        schedule_display_reconfig(daemon);
        request_retry_sync(daemon, 0.35);
    }
}

static void tracked_prune_stale(Daemon *daemon)
{
    size_t kept = 0;
    for (size_t i = 0; i < daemon->tracked_count; i++) {
        uint32_t window_id = daemon->tracked[i].window_id;
        if (find_node_anywhere(daemon, window_id, NULL) != NULL ||
            scratchpad_find_by_window_id(daemon, window_id) >= 0) {
            if (kept != i) {
                daemon->tracked[kept] = daemon->tracked[i];
            }
            kept++;
        }
    }
    daemon->tracked_count = kept;
}

static void tracked_set(Daemon *daemon, uint32_t window_id, pid_t pid)
{
    for (size_t i = 0; i < daemon->tracked_count; i++) {
        if (daemon->tracked[i].window_id == window_id) {
            daemon->tracked[i].pid = pid;
            return;
        }
    }
    if (daemon->tracked_count == daemon->tracked_capacity) {
        tracked_prune_stale(daemon);
        if (daemon->tracked_count == daemon->tracked_capacity) {
            if (daemon->tracked_capacity >= MAX_TRACKED_TABLE) {
                fprintf(stderr, "bspm: tracked window table is full\n");
                return;
            }
            size_t new_capacity = daemon->tracked_capacity == 0
                                      ? 32
                                      : daemon->tracked_capacity * 2;
            if (new_capacity > MAX_TRACKED_TABLE) {
                new_capacity = MAX_TRACKED_TABLE;
            }
            TrackedWindow *grown =
                realloc(daemon->tracked, new_capacity * sizeof(*grown));
            if (grown == NULL) {
                fprintf(stderr, "bspm: failed to grow tracked window table\n");
                return;
            }
            daemon->tracked = grown;
            daemon->tracked_capacity = new_capacity;
        }
    }
    daemon->tracked[daemon->tracked_count].window_id = window_id;
    daemon->tracked[daemon->tracked_count].pid = pid;
    daemon->tracked[daemon->tracked_count].is_hidden = false;
    daemon->tracked[daemon->tracked_count].has_saved_frame = false;
    memset(&daemon->tracked[daemon->tracked_count].saved_frame, 0,
           sizeof(daemon->tracked[daemon->tracked_count].saved_frame));
    daemon->tracked_count++;
}

static TrackedWindow *tracked_get(Daemon *daemon, uint32_t window_id)
{
    for (size_t i = 0; i < daemon->tracked_count; i++) {
        if (daemon->tracked[i].window_id == window_id) {
            return &daemon->tracked[i];
        }
    }
    return NULL;
}

static bool tracked_get_pid(const Daemon *daemon, uint32_t window_id, pid_t *pid)
{
    for (size_t i = 0; i < daemon->tracked_count; i++) {
        if (daemon->tracked[i].window_id == window_id) {
            if (pid != NULL) {
                *pid = daemon->tracked[i].pid;
            }
            return true;
        }
    }
    return false;
}

static void tracked_remove(Daemon *daemon, uint32_t window_id)
{
    for (size_t i = 0; i < daemon->tracked_count; i++) {
        if (daemon->tracked[i].window_id == window_id) {
            daemon->tracked[i] = daemon->tracked[daemon->tracked_count - 1];
            daemon->tracked_count--;
            return;
        }
    }
}

static bool ascii_case_equal(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool ascii_contains_case_insensitive(const char *haystack, const char *needle)
{
    if (needle == NULL || needle[0] == '\0') {
        return true;
    }
    if (haystack == NULL) {
        return false;
    }
    size_t needle_len = strlen(needle);
    for (const char *cursor = haystack; *cursor != '\0'; cursor++) {
        size_t i = 0;
        while (i < needle_len && cursor[i] != '\0' &&
               tolower((unsigned char)cursor[i]) ==
                   tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == needle_len) {
            return true;
        }
    }
    return false;
}

static bool rule_target_matches(const WindowRule *rule, const AxAppInfo *info)
{
    if (strcmp(rule->target, "*") == 0) {
        return true;
    }
    if (info->bundle_id[0] != '\0' &&
        ascii_case_equal(rule->target, info->bundle_id)) {
        return true;
    }
    if (info->app_name[0] != '\0' &&
        ascii_case_equal(rule->target, info->app_name)) {
        return true;
    }
    return false;
}

static bool window_rule_matches(const WindowRule *rule, const AxAppInfo *info,
                                const char *title)
{
    if (!rule_target_matches(rule, info)) {
        return false;
    }
    if (rule->title_substr[0] != '\0' &&
        !ascii_contains_case_insensitive(title, rule->title_substr)) {
        return false;
    }
    return true;
}

static void match_window_rules(Daemon *daemon, const AxAppInfo *info,
                               const char *title, RuleState *out_state,
                               int *out_desktop)
{
    RuleState state = RULE_STATE_NONE;
    int desktop = -1;
    for (size_t i = 0; i < daemon->rule_count; i++) {
        const WindowRule *rule = &daemon->rules[i];
        if (!window_rule_matches(rule, info, title)) {
            continue;
        }
        if (rule->state != RULE_STATE_NONE) {
            state = rule->state;
        }
        if (rule->desktop >= 0) {
            desktop = rule->desktop;
        }
    }
    *out_state = state;
    *out_desktop = desktop;
}

static void resolve_window_rule(Daemon *daemon, pid_t pid,
                                AXUIElementRef element, RuleState *out_state,
                                int *out_desktop)
{
    AxAppInfo info;
    memset(&info, 0, sizeof(info));
    ax_get_app_info(pid, &info);

    char title[256];
    title[0] = '\0';
    if (element != NULL) {
        (void)ax_get_window_title(element, title, sizeof(title));
    }
    match_window_rules(daemon, &info, title, out_state, out_desktop);
}

static bool node_matches_rule(Daemon *daemon, Node *node, const WindowRule *rule)
{
    if (node == NULL || !node_is_leaf(node) || node->ax_ref == NULL) {
        return false;
    }
    pid_t pid = 0;
    if (!tracked_get_pid(daemon, node->window_id, &pid)) {
        if (AXUIElementGetPid((AXUIElementRef)node->ax_ref, &pid) != kAXErrorSuccess) {
            return false;
        }
    }
    AxAppInfo info;
    memset(&info, 0, sizeof(info));
    ax_get_app_info(pid, &info);

    char title[256];
    title[0] = '\0';
    (void)ax_get_window_title((AXUIElementRef)node->ax_ref, title, sizeof(title));
    return window_rule_matches(rule, &info, title);
}

static bool live_ids_contains(const uint32_t *ids, size_t count, uint32_t window_id);

static bool ignored_cache_contains(const Daemon *daemon, uint32_t window_id)
{
    for (size_t i = 0; i < daemon->ignored_count; i++) {
        if (daemon->ignored_windows[i] == window_id) {
            return true;
        }
    }
    return false;
}

static bool ignored_cache_add(Daemon *daemon, uint32_t window_id)
{
    if (ignored_cache_contains(daemon, window_id)) {
        return true;
    }
    if (daemon->ignored_count >= MAX_LIVE_WINDOWS) {
        fprintf(stderr, "bspm: ignored window cache is full\n");
        return false;
    }
    daemon->ignored_windows[daemon->ignored_count++] = window_id;
    return true;
}

static void ignored_cache_clear(Daemon *daemon)
{
    daemon->ignored_count = 0;
}

static void ignored_cache_prune(Daemon *daemon, const uint32_t *live_ids,
                                size_t live_count)
{
    size_t kept = 0;
    for (size_t i = 0; i < daemon->ignored_count; i++) {
        if (live_ids_contains(live_ids, live_count, daemon->ignored_windows[i])) {
            daemon->ignored_windows[kept++] = daemon->ignored_windows[i];
        }
    }
    daemon->ignored_count = kept;
}

static void unobserve_window(Daemon *daemon, Node *node)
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

static void observe_window(Daemon *daemon, uint32_t window_id, pid_t pid,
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

static Node *insert_window(Daemon *daemon, Desktop *desktop, Node *target,
                            uint32_t window_id, AXUIElementRef element,
                            bool floating, const TreeRect *floating_rect)
{
    if (element == NULL) {
        return NULL;
    }

    FloatSnapshot snapshot;
    snapshot_init(&snapshot);
    capture_floating(&desktop->tree, &snapshot);

    void *retained = (void *)CFRetain(element);
    bool used_preselect = false;
    Direction pre_dir = DIR_EAST;
    if (!floating && desktop->has_preselect) {
        Node *pre_target = target;
        if (desktop->preselect_window_id != 0) {
            Node *found_pre = tree_find_window(&desktop->tree,
                                               desktop->preselect_window_id);
            if (found_pre != NULL && node_is_leaf(found_pre) &&
                !found_pre->floating) {
                pre_target = found_pre;
            }
        }
        if (pre_target != NULL && node_is_leaf(pre_target)) {
            target = pre_target;
            used_preselect = true;
            pre_dir = desktop->preselect_dir;
        }
        desktop->has_preselect = false;
        desktop->preselect_window_id = 0;
    }

    Node *leaf = used_preselect
                     ? tree_insert_dir(&desktop->tree, target, window_id,
                                       retained, pre_dir)
                     : tree_insert(&desktop->tree, target, window_id, retained);
    if (leaf == NULL) {
        CFRelease(retained);
        snapshot_free(&snapshot);
        return NULL;
    }

    if (target != NULL && target->split_type != SPLIT_NONE) {
        double ratio = daemon->config_split_ratio;
        if (used_preselect && (pre_dir == DIR_WEST || pre_dir == DIR_NORTH)) {
            ratio = 1.0 - ratio;
            if (ratio < TREE_MIN_RATIO) {
                ratio = TREE_MIN_RATIO;
            }
            if (ratio > TREE_MAX_RATIO) {
                ratio = TREE_MAX_RATIO;
            }
        }
        target->split_ratio = ratio;
    }
    leaf->floating = floating;
    layout_tree_for_daemon(daemon, &desktop->tree);
    restore_floating(&desktop->tree, &snapshot);
    if (floating && floating_rect != NULL) {
        leaf->rect = *floating_rect;
    }
    snapshot_free(&snapshot);
    broadcast_status(daemon);
    return leaf;
}

static void remove_window_node(Daemon *daemon, int desktop_index, Node *node)
{
    Desktop *desktop = &daemon->desktops[desktop_index];
    uint32_t window_id = node->window_id;
    bool was_focused = desktop->focused_window_id == window_id;

    unobserve_window(daemon, node);
    if (node->ax_ref != NULL) {
        AXUIElementRef element = (AXUIElementRef)node->ax_ref;
        node->ax_ref = NULL;
        CFRelease(element);
    }

    FloatSnapshot snapshot;
    snapshot_init(&snapshot);
    capture_floating(&desktop->tree, &snapshot);
    (void)tree_remove(&desktop->tree, node);
    restore_floating(&desktop->tree, &snapshot);
    snapshot_free(&snapshot);

    if (desktop->fullscreen_window_id == window_id) {
        desktop->fullscreen_window_id = 0;
    }
    if (desktop->preselect_window_id == window_id) {
        desktop->has_preselect = false;
        desktop->preselect_window_id = 0;
    }
    if (desktop->last_focused_window_id == window_id) {
        desktop->last_focused_window_id = 0;
    }
    if (was_focused) {
        Node *next = NULL;
        if (desktop->last_focused_window_id != 0) {
            next = tree_find_window(&desktop->tree,
                                    desktop->last_focused_window_id);
        }
        if (next == NULL) {
            next = tree_biggest(&desktop->tree);
        }
        desktop->focused_window_id = next != NULL ? next->window_id : 0;
        if (desktop->focused_window_id == desktop->last_focused_window_id) {
            desktop->last_focused_window_id = 0;
        }
    }
    broadcast_status(daemon);
    state_save(daemon);
}

static bool node_park_point(Daemon *daemon, Node *node,
                            double *out_x, double *out_y)
{
    double win_w = 0.0;
    if (daemon->park_cfg.corner == AX_PARK_BOTTOM_LEFT ||
        daemon->park_cfg.corner == AX_PARK_OUTER_LEFT) {
        TrackedWindow *tracked = tracked_get(daemon, node->window_id);
        if (tracked != NULL && tracked->has_saved_frame &&
            tracked->saved_frame.width > 0.0) {
            win_w = tracked->saved_frame.width;
        } else if (node->rect.width > 0.0) {
            win_w = node->rect.width;
        } else if (node->ax_ref != NULL) {
            double x = 0.0;
            double y = 0.0;
            double w = 0.0;
            double h = 0.0;
            if (ax_get_window_frame((AXUIElementRef)node->ax_ref,
                                    &x, &y, &w, &h)) {
                win_w = w;
            }
        }
    }
    if (ax_get_park_point(&daemon->park_cfg, win_w, out_x, out_y)) {
        return true;
    }
    *out_x = daemon->screen_max_x - 1.0;
    *out_y = daemon->screen_max_y - 1.0;
    return false;
}

static bool move_node_hidden(Daemon *daemon, Node *node)
{
    node->hidden = true;
    TrackedWindow *tracked = tracked_get(daemon, node->window_id);
    bool have_saved = false;
    TreeRect saved = {0.0, 0.0, 0.0, 0.0};
    if (node->floating && tracked != NULL && !tracked->is_hidden &&
        node->ax_ref != NULL) {
        double x = 0.0;
        double y = 0.0;
        double w = 0.0;
        double h = 0.0;
        if (ax_get_window_frame((AXUIElementRef)node->ax_ref, &x, &y, &w, &h) &&
            !ax_is_point_in_park_zone(&daemon->park_cfg, x, y, 8.0)) {
            saved.x = x;
            saved.y = y;
            saved.width = w;
            saved.height = h;
            have_saved = true;
        }
    }

    bool ok = true;
    bool minimized = node->ax_ref != NULL &&
                     ax_window_is_minimized((AXUIElementRef)node->ax_ref);
    if (node->ax_ref == NULL) {
        ok = false;
    } else if (!minimized) {
        double px = 0.0;
        double py = 0.0;
        (void)node_park_point(daemon, node, &px, &py);
        bool previous = daemon->is_applying_layout;
        daemon->is_applying_layout = true;
        ok = ax_move_only((AXUIElementRef)node->ax_ref, px, py);
        daemon->is_applying_layout = previous;
    }

    if (tracked != NULL) {
        if (ok) {
            if (node->floating && !tracked->is_hidden) {
                if (have_saved) {
                    tracked->saved_frame = saved;
                    tracked->has_saved_frame = true;
                }
            }
            tracked->is_hidden = true;
        } else {
            tracked->is_hidden = false;
            request_retry_sync(daemon, RETRY_SYNC_DELAY_SEC);
        }
    } else if (!ok) {
        request_retry_sync(daemon, RETRY_SYNC_DELAY_SEC);
    }
    daemon->self_apply_guard_until =
        CFAbsoluteTimeGetCurrent() + SELF_APPLY_GUARD_SEC;
    return ok;
}

static void focus_window(Daemon *daemon, AXUIElementRef element)
{
    if (element == NULL) {
        return;
    }
    bool previous = daemon->is_applying_layout;
    daemon->is_applying_layout = true;
    (void)ax_focus(element);
    daemon->is_applying_layout = previous;
    daemon->ignore_layout_events_until = CFAbsoluteTimeGetCurrent() + LAYOUT_EVENT_COOLDOWN_SEC;
}

static bool apply_visible_walk(Daemon *daemon, Node *node,
                               uint32_t fs_window_id, TreeRect fs_rect)
{
    if (node == NULL) {
        return true;
    }
    if (!node_is_leaf(node)) {
        bool first_ok = apply_visible_walk(daemon, node->first_child,
                                           fs_window_id, fs_rect);
        bool second_ok = apply_visible_walk(daemon, node->second_child,
                                            fs_window_id, fs_rect);
        return first_ok && second_ok;
    }
    node->hidden = false;
    TrackedWindow *tracked = tracked_get(daemon, node->window_id);
    if (fs_window_id != 0 && node->window_id == fs_window_id) {
        if (tracked != NULL) {
            tracked->is_hidden = false;
        }
        if (node->ax_ref == NULL) {
            return false;
        }
        if (ax_window_is_minimized((AXUIElementRef)node->ax_ref)) {
            return true;
        }
        return ax_move_resize((AXUIElementRef)node->ax_ref,
                              CGRectMake(fs_rect.x, fs_rect.y,
                                         fs_rect.width, fs_rect.height));
    }
    if (node->floating) {
        if (node->ax_ref == NULL) {
            if (tracked != NULL) {
                tracked->is_hidden = false;
            }
            return false;
        }
        if (tracked != NULL && tracked->is_hidden && tracked->has_saved_frame) {
            if (ax_window_is_minimized((AXUIElementRef)node->ax_ref)) {
                tracked->is_hidden = false;
                return true;
            }
            TreeRect r = tracked->saved_frame;
            if (!ax_move_resize((AXUIElementRef)node->ax_ref,
                                CGRectMake(r.x, r.y, r.width, r.height))) {
                return false;
            }
            node->rect = tracked->saved_frame;
            tracked->is_hidden = false;
        } else if (tracked != NULL) {
            tracked->is_hidden = false;
        }
        return true;
    }

    if (tracked != NULL) {
        tracked->is_hidden = false;
    }
    if (node->ax_ref == NULL) {
        return false;
    }
    if (ax_window_is_minimized((AXUIElementRef)node->ax_ref)) {
        return true;
    }
    TreeRect r = node->rect;
    return ax_move_resize((AXUIElementRef)node->ax_ref,
                          CGRectMake(r.x, r.y, r.width, r.height));
}

static bool apply_hidden_walk(Daemon *daemon, Node *node)
{
    if (node == NULL) {
        return true;
    }
    if (!node_is_leaf(node)) {
        bool first_ok = apply_hidden_walk(daemon, node->first_child);
        bool second_ok = apply_hidden_walk(daemon, node->second_child);
        return first_ok && second_ok;
    }
    return move_node_hidden(daemon, node);
}

static bool apply_desktop_frames(Daemon *daemon, int desktop_index, bool active)
{
    Desktop *desktop = &daemon->desktops[desktop_index];
    bool previous = daemon->is_applying_layout;
    daemon->is_applying_layout = true;
    ax_batch_begin();
    bool ok = true;
    if (active) {
        layout_tree_preserve(daemon, &desktop->tree);
        uint32_t fs_id = desktop->fullscreen_window_id;
        if (fs_id != 0 && tree_find_window(&desktop->tree, fs_id) == NULL) {
            desktop->fullscreen_window_id = 0;
            fs_id = 0;
        }
        TreeRect fs_rect = desktop->tree.bounds;
        double pad = desktop->tree.top_padding > 0.0
                         ? desktop->tree.top_padding
                         : 0.0;
        fs_rect.y += pad;
        fs_rect.height = fs_rect.height > pad ? fs_rect.height - pad : 0.0;
        ok = apply_visible_walk(daemon, desktop->tree.root, fs_id, fs_rect);
    } else {
        ok = apply_hidden_walk(daemon, desktop->tree.root);
    }
    ax_batch_end();
    daemon->is_applying_layout = previous;
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    daemon->ignore_layout_events_until = now + LAYOUT_EVENT_COOLDOWN_SEC;
    daemon->self_apply_guard_until = now + SELF_APPLY_GUARD_SEC;
    if (!ok) {
        request_retry_sync(daemon, RETRY_SYNC_DELAY_SEC);
    }
    return ok;
}

static void update_active_desktop(Daemon *daemon)
{
    (void)apply_desktop_frames(daemon, daemon->active_desktop, true);
}

static void retry_sync_timer_cb(CFRunLoopTimerRef timer, void *info);

static void cancel_retry_sync_timer(Daemon *daemon)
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

static void request_retry_sync(Daemon *daemon, double delay)
{
    if (daemon == NULL || daemon->shutting_down) {
        return;
    }
    daemon->retry_needed = true;
    if (daemon->retry_sync_attempts >= MAX_RETRY_SYNC_ATTEMPTS) {
        return;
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

static void broadcast_warning(Daemon *d, const char *msg)
{
    if (d == NULL || msg == NULL) {
        return;
    }
    char buf[256];
    int written = snprintf(buf, sizeof(buf), "warn %s\n", msg);
    if (written <= 0) {
        return;
    }
    size_t length = (size_t)written < sizeof(buf) ? (size_t)written
                                                  : sizeof(buf) - 1;
    for (size_t i = 0; i < 8; i++) {
        int fd = d->subscribers[i];
        if (fd < 0) {
            continue;
        }
        ssize_t sent = write(fd, buf, length);
        if (sent <= 0 || (size_t)sent != length) {
            close(fd);
            d->subscribers[i] = -1;
        }
    }
}

static bool node_has_min_size_overflow(Daemon *d, const Node *node)
{
    if (node == NULL) {
        return false;
    }
    if (!node_is_leaf(node)) {
        return node_has_min_size_overflow(d, node->first_child) ||
               node_has_min_size_overflow(d, node->second_child);
    }
    if (node->floating || node->hidden || node->ax_ref == NULL) {
        return false;
    }
    TrackedWindow *tracked = tracked_get(d, node->window_id);
    if (tracked != NULL && tracked->is_hidden) {
        return false;
    }
    if (ax_window_is_minimized((AXUIElementRef)node->ax_ref)) {
        return false;
    }
    double ax_x = 0.0;
    double ax_y = 0.0;
    double ax_w = 0.0;
    double ax_h = 0.0;
    if (!ax_get_window_frame((AXUIElementRef)node->ax_ref,
                             &ax_x, &ax_y, &ax_w, &ax_h)) {
        return false;
    }
    (void)ax_x;
    (void)ax_y;
    return ax_w > node->rect.width + MIN_SIZE_OVERFLOW_PX ||
           ax_h > node->rect.height + MIN_SIZE_OVERFLOW_PX;
}

static bool active_desktop_has_min_size_overflow(Daemon *d)
{
    if (d == NULL) {
        return false;
    }
    return node_has_min_size_overflow(
        d, d->desktops[d->active_desktop].tree.root);
}

static Node *node_by_ax_element_walk(Node *node, AXUIElementRef element, int *desktop_index,
                                     int current_desktop)
{
    if (node == NULL) {
        return NULL;
    }
    if (node_is_leaf(node)) {
        if (node->ax_ref != NULL && CFEqual(node->ax_ref, element)) {
            if (desktop_index != NULL) {
                *desktop_index = current_desktop;
            }
            return node;
        }
        return NULL;
    }
    Node *found = node_by_ax_element_walk(node->first_child, element,
                                          desktop_index, current_desktop);
    if (found != NULL) {
        return found;
    }
    return node_by_ax_element_walk(node->second_child, element,
                                   desktop_index, current_desktop);
}

static void switch_desktop(Daemon *daemon, int target);
static void cancel_switch_timer(Daemon *daemon);
static void flush_pending_desktop_switch(Daemon *daemon);

static void set_cloexec(int fd)
{
    if (fd < 0) {
        return;
    }
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

static void record_window_destroyed(Daemon *daemon, pid_t pid)
{
    if (daemon == NULL || pid <= 0) {
        return;
    }
    daemon->last_destroy_pid = pid;
    daemon->last_destroy_time = CFAbsoluteTimeGetCurrent();
}

static Node *find_node_by_ax_element(Daemon *daemon, AXUIElementRef element,
                                     int *desktop_index)
{
    if (daemon == NULL || element == NULL) {
        return NULL;
    }
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        Node *node = node_by_ax_element_walk(daemon->desktops[i].tree.root,
                                             element, NULL, i);
        if (node != NULL) {
            if (desktop_index != NULL) {
                *desktop_index = i;
            }
            return node;
        }
    }
    return NULL;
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

static bool node_is_visible_window(Daemon *daemon, Node *node)
{
    if (node == NULL || !node_is_leaf(node) || node->hidden ||
        node->ax_ref == NULL) {
        return false;
    }
    TrackedWindow *tracked = tracked_get(daemon, node->window_id);
    if (tracked != NULL && tracked->is_hidden) {
        return false;
    }
    AXUIElementRef ax_ref = (AXUIElementRef)node->ax_ref;
    if (!ax_is_window_valid(ax_ref)) {
        return false;
    }
    return !ax_window_is_minimized(ax_ref);
}

static bool node_is_exposed(Daemon *daemon, Node *node)
{
    if (node == NULL || !node_is_leaf(node) || node->hidden ||
        node->ax_ref == NULL) {
        return false;
    }
    TrackedWindow *tracked = tracked_get(daemon, node->window_id);
    if (tracked != NULL && tracked->is_hidden) {
        return false;
    }
    return true;
}

static bool active_desktop_has_visible_walk(Daemon *daemon, Node *node)
{
    if (node == NULL) {
        return false;
    }
    if (!node_is_leaf(node)) {
        return active_desktop_has_visible_walk(daemon, node->first_child) ||
               active_desktop_has_visible_walk(daemon, node->second_child);
    }
    return node_is_visible_window(daemon, node);
}

static bool active_desktop_has_visible_window(Daemon *daemon)
{
    if (daemon == NULL) {
        return false;
    }
    return active_desktop_has_visible_walk(
        daemon, daemon->desktops[daemon->active_desktop].tree.root);
}

static pid_t node_pid(Daemon *daemon, Node *node)
{
    pid_t pid = 0;
    if (node == NULL) {
        return 0;
    }
    if (tracked_get_pid(daemon, node->window_id, &pid)) {
        return pid;
    }
    if (node->ax_ref != NULL &&
        AXUIElementGetPid((AXUIElementRef)node->ax_ref, &pid) ==
            kAXErrorSuccess) {
        return pid;
    }
    return 0;
}

static void find_active_pid_walk(Daemon *daemon, Node *node, pid_t pid,
                                 Node **out_valid, bool *out_any)
{
    if (node == NULL) {
        return;
    }
    if (!node_is_leaf(node)) {
        find_active_pid_walk(daemon, node->first_child, pid, out_valid,
                             out_any);
        find_active_pid_walk(daemon, node->second_child, pid, out_valid,
                             out_any);
        return;
    }
    if (!node_is_exposed(daemon, node) || node_pid(daemon, node) != pid) {
        return;
    }
    *out_any = true;
    if (*out_valid == NULL &&
        !ax_window_is_minimized((AXUIElementRef)node->ax_ref) &&
        ax_is_window_valid((AXUIElementRef)node->ax_ref)) {
        *out_valid = node;
    }
}

static Node *find_first_leaf_for_pid(Daemon *daemon, Node *node, pid_t pid)
{
    if (node == NULL) {
        return NULL;
    }
    if (!node_is_leaf(node)) {
        Node *found = find_first_leaf_for_pid(daemon, node->first_child, pid);
        if (found != NULL) {
            return found;
        }
        return find_first_leaf_for_pid(daemon, node->second_child, pid);
    }
    if (node_pid(daemon, node) == pid) {
        return node;
    }
    return NULL;
}

static void cancel_pending_focus_desktop_timer(Daemon *daemon)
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

static void cancel_focus_guard_timers(Daemon *daemon)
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

static bool schedule_pending_focus_desktop_timer(Daemon *d, uint32_t window_id,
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

static void update_focus_from_element(Daemon *daemon, AXUIElementRef element,
                                      pid_t event_pid, bool is_app_activation)
{
    if (element == NULL) {
        return;
    }
    if (daemon->is_applying_layout ||
        CFAbsoluteTimeGetCurrent() < daemon->ignore_layout_events_until) {
        return;
    }

    Node *found = NULL;
    int found_desktop = -1;
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        Node *node = node_by_ax_element_walk(daemon->desktops[i].tree.root,
                                             element, NULL, i);
        if (node != NULL) {
            found = node;
            found_desktop = i;
            break;
        }
    }

    if (found == NULL) {
        CFTypeRef focused_ref = NULL;
        AXError error = ax_copy_attribute_value(element,
                                                kAXFocusedWindowAttribute,
                                                &focused_ref);
        if (error == kAXErrorSuccess && focused_ref != NULL &&
            CFGetTypeID(focused_ref) == AXUIElementGetTypeID()) {
            for (int i = 0; i < DESKTOP_COUNT; i++) {
                Node *node = node_by_ax_element_walk(daemon->desktops[i].tree.root,
                                                     (AXUIElementRef)focused_ref, NULL, i);
                if (node != NULL) {
                    found = node;
                    found_desktop = i;
                    break;
                }
            }
        }
        if (focused_ref != NULL) {
            CFRelease(focused_ref);
        }
    }

    if (found == NULL && is_app_activation && event_pid > 0) {
        Node *active_valid = NULL;
        bool active_any = false;
        find_active_pid_walk(
            daemon, daemon->desktops[daemon->active_desktop].tree.root,
            event_pid, &active_valid, &active_any);
        if (!active_any) {
            for (int i = 0; i < DESKTOP_COUNT; i++) {
                if (i == daemon->active_desktop) {
                    continue;
                }
                Desktop *desktop = &daemon->desktops[i];
                if (desktop->tree.root == NULL) {
                    continue;
                }
                Node *candidate = NULL;
                if (desktop->focused_window_id != 0) {
                    Node *focused = tree_find_window(
                        &desktop->tree, desktop->focused_window_id);
                    if (focused != NULL && node_is_leaf(focused) &&
                        node_pid(daemon, focused) == event_pid) {
                        candidate = focused;
                    }
                }
                if (candidate == NULL) {
                    candidate = find_first_leaf_for_pid(
                        daemon, desktop->tree.root, event_pid);
                }
                if (candidate != NULL) {
                    found = candidate;
                    found_desktop = i;
                    break;
                }
            }
        }
    }

    if (found == NULL) {
        return;
    }

    if (event_pid <= 0) {
        event_pid = node_pid(daemon, found);
    }
    TrackedWindow *tracked = tracked_get(daemon, found->window_id);
    bool is_parked = found->hidden || (tracked != NULL && tracked->is_hidden);

    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    bool guard_active =
        daemon->last_destroy_pid > 0 &&
        (now - daemon->last_destroy_time) <= CMD_W_GUARD_SEC;
    bool other_desktop = found_desktop != daemon->active_desktop;

    if (is_parked && (!is_app_activation || guard_active)) {
        double wx = 0.0;
        double wy = 0.0;
        double ww = 0.0;
        double wh = 0.0;
        bool in_park_zone =
            found->ax_ref != NULL &&
            ax_get_window_frame((AXUIElementRef)found->ax_ref,
                                &wx, &wy, &ww, &wh) &&
            ax_is_point_in_park_zone(&daemon->park_cfg, wx, wy, 8.0);
        if (in_park_zone) {
            if (guard_active) {
                cancel_pending_focus_desktop_timer(daemon);
                ensure_active_focus_after_change(daemon, found->window_id);
            }
            return;
        }
    }

    if (other_desktop || is_parked) {
        if (guard_active && event_pid == daemon->last_destroy_pid) {
            cancel_pending_focus_desktop_timer(daemon);
            ensure_active_focus_after_change(daemon, found->window_id);
            return;
        }

        Node *valid_same_pid = NULL;
        bool any_same_pid = false;
        find_active_pid_walk(
            daemon, daemon->desktops[daemon->active_desktop].tree.root,
            event_pid, &valid_same_pid, &any_same_pid);
        if (!any_same_pid) {
            cancel_pending_focus_desktop_timer(daemon);
            desktop_set_focus(&daemon->desktops[found_desktop],
                              found->window_id);
            if (other_desktop) {
                switch_desktop(daemon, found_desktop);
            }
            return;
        }
        if (valid_same_pid == NULL) {
            cancel_pending_focus_desktop_timer(daemon);
            ensure_active_focus_after_change(daemon, found->window_id);
            return;
        }
        if (!schedule_pending_focus_desktop_timer(
                daemon, found->window_id, found_desktop, event_pid, now)) {
            desktop_set_focus(&daemon->desktops[found_desktop],
                              found->window_id);
            if (other_desktop) {
                switch_desktop(daemon, found_desktop);
            }
        }
        return;
    }

    cancel_pending_focus_desktop_timer(daemon);
    desktop_set_focus(&daemon->desktops[found_desktop], found->window_id);
    if (other_desktop) {
        switch_desktop(daemon, found_desktop);
    }
}

static void daemon_event_callback(AXObserverRef observer, AXUIElementRef element,
                                  CFStringRef notification, void *context);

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

static void id_list_push(WindowIdList *list, uint32_t window_id)
{
    if (list->count == list->capacity) {
        size_t new_capacity = list->capacity == 0 ? 32 : list->capacity * 2;
        uint32_t *grown = realloc(list->items, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            return;
        }
        list->items = grown;
        list->capacity = new_capacity;
    }
    list->items[list->count++] = window_id;
}

static void collect_leaf_ids_walk(const Node *node, WindowIdList *list)
{
    if (node == NULL) {
        return;
    }
    if (node_is_leaf(node)) {
        id_list_push(list, node->window_id);
        return;
    }
    collect_leaf_ids_walk(node->first_child, list);
    collect_leaf_ids_walk(node->second_child, list);
}

static bool live_ids_contains(const uint32_t *ids, size_t count, uint32_t window_id)
{
    for (size_t i = 0; i < count; i++) {
        if (ids[i] == window_id) {
            return true;
        }
    }
    return false;
}

static void sanitize_title(const char *src, char *dst, size_t cap);

static void resolve_app_id(pid_t pid, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (pid <= 0) {
        return;
    }
    AxAppInfo info;
    memset(&info, 0, sizeof(info));
    if (!ax_get_app_info(pid, &info)) {
        return;
    }
    const char *src = info.bundle_id[0] != '\0' ? info.bundle_id : info.app_name;
    if (src[0] == '\0') {
        return;
    }
    size_t len = strlen(src);
    if (len >= cap) {
        len = cap - 1;
    }
    memcpy(out, src, len);
    out[len] = '\0';
}

static void encode_state_token(const char *src, char *dst, size_t cap)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    if (src == NULL || src[0] == '\0') {
        if (cap >= 2) {
            dst[0] = '-';
            dst[1] = '\0';
        } else {
            dst[0] = '\0';
        }
        return;
    }
    if (strcmp(src, "-") == 0 && cap >= 4) {
        memcpy(dst, "%2D", 4);
        return;
    }
    static const char hex[] = "0123456789ABCDEF";
    size_t out = 0;
    for (const unsigned char *cursor = (const unsigned char *)src;
         *cursor != '\0'; cursor++) {
        unsigned char c = *cursor;
        if (c <= 0x20 || c == 0x7f || c == '%') {
            if (out + 4 > cap) {
                break;
            }
            dst[out++] = '%';
            dst[out++] = hex[(c >> 4) & 0x0f];
            dst[out++] = hex[c & 0x0f];
        } else {
            if (out + 2 > cap) {
                break;
            }
            dst[out++] = (char)c;
        }
    }
    if (out == 0 && cap >= 2) {
        dst[out++] = '-';
    }
    dst[out] = '\0';
}

static int hex_digit_value(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

static void decode_state_token(const char *src, char *dst, size_t cap)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (src == NULL || src[0] == '\0' || strcmp(src, "-") == 0) {
        return;
    }
    size_t out = 0;
    for (size_t i = 0; src[i] != '\0' && out + 1 < cap; i++) {
        if (src[i] == '%' && src[i + 1] != '\0' && src[i + 2] != '\0') {
            int hi = hex_digit_value(src[i + 1]);
            int lo = hex_digit_value(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                unsigned char val = (unsigned char)((hi << 4) | lo);
                if (val != '\0') {
                    dst[out++] = (char)val;
                }
                i += 2;
                continue;
            }
        }
        dst[out++] = src[i];
    }
    dst[out] = '\0';
}

static bool saved_pid_matches_app(const SavedWindow *saved, pid_t pid,
                                  const char *app_id)
{
    if (saved->pid != pid) {
        return false;
    }
    if (saved->app_id[0] != '\0' && app_id != NULL && app_id[0] != '\0' &&
        strcmp(saved->app_id, app_id) != 0) {
        return false;
    }
    return true;
}

static bool saved_app_matches(const SavedWindow *saved, const char *app_id)
{
    return saved->app_id[0] != '\0' && app_id != NULL && app_id[0] != '\0' &&
           strcmp(saved->app_id, app_id) == 0;
}

static SavedWindow *find_saved_window(pid_t pid, const char *app_id,
                                      const char *title)
{
    char clean_title[256];
    sanitize_title(title, clean_title, sizeof(clean_title));
    SavedWindow *match_app_title = NULL;
    SavedWindow *match_pid = NULL;
    SavedWindow *match_app = NULL;
    for (size_t i = 0; i < g_saved_window_count; i++) {
        SavedWindow *saved = &g_saved_windows[i];
        if (saved->used) {
            continue;
        }
        bool pid_ok = saved_pid_matches_app(saved, pid, app_id);
        bool app_ok = saved_app_matches(saved, app_id);
        bool title_ok = strcmp(saved->title, clean_title) == 0;
        if (pid_ok && title_ok) {
            return saved;
        }
        if (match_app_title == NULL && app_ok && title_ok) {
            match_app_title = saved;
        }
        if (match_pid == NULL && pid_ok) {
            match_pid = saved;
        }
        if (match_app == NULL && app_ok) {
            match_app = saved;
        }
    }
    if (match_app_title != NULL) {
        return match_app_title;
    }
    if (match_pid != NULL) {
        return match_pid;
    }
    return match_app;
}

typedef struct {
    size_t list_index;
    size_t saved_index;
    bool has_saved;
    bool eligible;
    char title[256];
    char app_id[128];
} RestoreOrderEntry;

static int compare_restore_order(const void *a, const void *b)
{
    const RestoreOrderEntry *ea = (const RestoreOrderEntry *)a;
    const RestoreOrderEntry *eb = (const RestoreOrderEntry *)b;
    if (ea->saved_index != eb->saved_index) {
        return ea->saved_index < eb->saved_index ? -1 : 1;
    }
    if (ea->list_index != eb->list_index) {
        return ea->list_index < eb->list_index ? -1 : 1;
    }
    return 0;
}

static AxWindow *ax_window_list_find(AxWindowList *list, uint32_t window_id)
{
    if (list == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (list->windows[i].window_id == window_id) {
            return &list->windows[i];
        }
    }
    return NULL;
}

static void detach_node_notifications(Daemon *daemon, Node *node, pid_t pid)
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

static bool rebind_node_ax_ref(Daemon *daemon, Node *node,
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

static bool sync_windows(Daemon *daemon, bool initial)
{
    if (daemon->syncing || daemon->is_applying_layout) {
        return false;
    }
    if (daemon_display_unavailable(daemon)) {
        return false;
    }
    daemon->syncing = true;

    uint32_t live_ids[MAX_LIVE_WINDOWS];
    size_t live_count = 0;
    bool live_ok = ax_collect_all_window_ids(live_ids, MAX_LIVE_WINDOWS, &live_count);
    bool need_retry = false;
    double retry_delay = RETRY_SYNC_DELAY_SEC;
    if (live_ok && live_count >= MAX_LIVE_WINDOWS) {
        fprintf(stderr, "bspm: live window id list is full\n");
        need_retry = true;
    }

    AxWindowList list;
    list.windows = NULL;
    list.count = 0;
    bool list_ok = ax_list_windows(&list);
    if (!list_ok) {
        need_retry = true;
    }

    bool changed = false;
    bool removed_active_focus = false;

    WindowIdList existing;
    existing.items = NULL;
    existing.count = 0;
    existing.capacity = 0;
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        collect_leaf_ids_walk(daemon->desktops[i].tree.root, &existing);
    }

    bool in_wake_grace =
        CFAbsoluteTimeGetCurrent() < daemon->wake_grace_until;

    for (int s = 0; s < SCRATCHPAD_SLOTS; s++) {
        ScratchpadSlot *sp = &daemon->scratchpads[s];
        if (sp->window_id == 0) {
            continue;
        }
        AXUIElementRef ax_ref = sp->ax_ref;
        bool in_live = live_ids_contains(live_ids, live_count, sp->window_id);
        AxWindow *match = list_ok ? ax_window_list_find(&list, sp->window_id)
                                  : NULL;
        bool valid = false;
        bool alive = false;
        bool minimized = false;
        bool fullscreen = false;
        bool app_hidden = false;
        if (match != NULL && match->element != NULL) {
            if (ax_ref == NULL || !CFEqual(ax_ref, match->element)) {
                if (sp->ax_ref != NULL) {
                    CFRelease(sp->ax_ref);
                }
                sp->ax_ref = (AXUIElementRef)CFRetain(match->element);
                sp->pid = match->pid;
                ax_ref = sp->ax_ref;
            }
            valid = true;
            alive = true;
            if (ax_ref != NULL) {
                minimized = ax_window_is_minimized(ax_ref);
            }
        } else {
            ax_probe_window(ax_ref, &valid, &alive);
            if (valid && ax_ref != NULL) {
                minimized = ax_window_is_minimized(ax_ref);
                fullscreen = ax_window_is_fullscreen(ax_ref);
            }
            pid_t pid = sp->pid;
            if (pid <= 0 && ax_ref != NULL &&
                AXUIElementGetPid(ax_ref, &pid) != kAXErrorSuccess) {
                pid = 0;
            }
            app_hidden = pid > 0 && ax_pid_is_hidden(pid);
        }
        if (in_wake_grace) {
            if (!valid || (!in_live && !alive)) {
                need_retry = true;
            }
            continue;
        }
        bool remove_sp = false;
        if (minimized || app_hidden || !valid) {
            remove_sp = true;
        } else {
            if (fullscreen || (!in_live && !alive)) {
                remove_sp = true;
            }
        }
        if (remove_sp) {
            scratchpad_clear_slot(daemon, s);
        }
    }

    for (size_t i = 0; i < existing.count; i++) {
        uint32_t window_id = existing.items[i];
        int desktop_index = -1;
        Node *node = find_node_anywhere(daemon, window_id, &desktop_index);
        if (node == NULL || desktop_index < 0) {
            continue;
        }
        AXUIElementRef ax_ref = (AXUIElementRef)node->ax_ref;
        bool in_live = live_ids_contains(live_ids, live_count, window_id);
        AxWindow *match = list_ok ? ax_window_list_find(&list, window_id)
                                  : NULL;
        bool valid = false;
        bool alive = false;
        bool minimized = false;
        bool fullscreen = false;
        bool app_hidden = false;

        if (match != NULL && match->element != NULL) {
            if (ax_ref == NULL || !CFEqual(ax_ref, match->element)) {
                if (rebind_node_ax_ref(daemon, node, match->element,
                                       match->pid)) {
                    ax_ref = (AXUIElementRef)node->ax_ref;
                    changed = true;
                }
            }
            valid = true;
            alive = true;
            if (ax_ref != NULL) {
                minimized = ax_window_is_minimized(ax_ref);
            }
        } else {
            ax_probe_window(ax_ref, &valid, &alive);
            if (valid && ax_ref != NULL) {
                minimized = ax_window_is_minimized(ax_ref);
                fullscreen = ax_window_is_fullscreen(ax_ref);
            }
            pid_t pid = 0;
            if (!tracked_get_pid(daemon, window_id, &pid) &&
                ax_ref != NULL &&
                AXUIElementGetPid(ax_ref, &pid) != kAXErrorSuccess) {
                pid = 0;
            }
            app_hidden = pid > 0 && ax_pid_is_hidden(pid);
        }

        if (in_wake_grace) {
            if (!valid || (!in_live && !alive)) {
                need_retry = true;
            }
            continue;
        }
        bool remove_node = false;
        bool record_destroy = false;
        if (minimized || app_hidden) {
            remove_node = true;
        } else if (!valid) {
            remove_node = true;
            record_destroy = true;
            need_retry = true;
        } else {
            if (fullscreen || (!in_live && !alive)) {
                remove_node = true;
                record_destroy = true;
            }
        }
        if (!remove_node) {
            continue;
        }
        if (desktop_index == daemon->active_desktop &&
            daemon->desktops[desktop_index].focused_window_id == window_id) {
            removed_active_focus = true;
        }
        if (record_destroy) {
            pid_t destroyed_pid = 0;
            if (!tracked_get_pid(daemon, window_id, &destroyed_pid) &&
                ax_ref != NULL &&
                AXUIElementGetPid(ax_ref, &destroyed_pid) != kAXErrorSuccess) {
                destroyed_pid = 0;
            }
            record_window_destroyed(daemon, destroyed_pid);
        }
        remove_window_node(daemon, desktop_index, node);
        changed = true;
    }
    free(existing.items);

    if (live_ok) {
        ignored_cache_prune(daemon, live_ids, live_count);
    }

    uint32_t last_added_id = 0;
    RestoreOrderEntry *restore_order = NULL;
    size_t restore_count = 0;
    if (list_ok) {
        if (daemon->restoring_state && list.count > 0) {
            restore_order = calloc(list.count, sizeof(*restore_order));
            if (restore_order != NULL) {
                restore_count = list.count;
                for (size_t k = 0; k < list.count; k++) {
                    restore_order[k].list_index = k;
                    restore_order[k].saved_index = SIZE_MAX;
                    restore_order[k].has_saved = false;
                    restore_order[k].eligible = false;
                    restore_order[k].app_id[0] = '\0';
                    restore_order[k].title[0] = '\0';
                    uint32_t wid = list.windows[k].window_id;
                    if (find_node_anywhere(daemon, wid, NULL) != NULL ||
                        find_node_by_ax_element(daemon, list.windows[k].element,
                                                NULL) != NULL ||
                        scratchpad_find_by_window_id(daemon, wid) >= 0 ||
                        scratchpad_find_by_ax(daemon, list.windows[k].element) >= 0 ||
                        ignored_cache_contains(daemon, wid)) {
                        continue;
                    }
                    restore_order[k].eligible = true;
                    resolve_app_id(list.windows[k].pid,
                                   restore_order[k].app_id,
                                   sizeof(restore_order[k].app_id));
                    char raw_title[256];
                    raw_title[0] = '\0';
                    (void)ax_get_window_title(list.windows[k].element,
                                              raw_title, sizeof(raw_title));
                    sanitize_title(raw_title, restore_order[k].title,
                                   sizeof(restore_order[k].title));
                }
                /* Pass 1: exact (pid, title) match for same-session restarts. */
                for (size_t k = 0; k < restore_count; k++) {
                    if (!restore_order[k].eligible) {
                        continue;
                    }
                    pid_t pid = list.windows[restore_order[k].list_index].pid;
                    for (size_t s = 0; s < g_saved_window_count; s++) {
                        SavedWindow *saved = &g_saved_windows[s];
                        if (!saved->used &&
                            saved_pid_matches_app(saved, pid,
                                                  restore_order[k].app_id) &&
                            strcmp(saved->title, restore_order[k].title) == 0) {
                            saved->used = true;
                            restore_order[k].saved_index = s;
                            restore_order[k].has_saved = true;
                            break;
                        }
                    }
                }
                /* Pass 2: exact (app_id, title) match across reboots. */
                for (size_t k = 0; k < restore_count; k++) {
                    if (!restore_order[k].eligible ||
                        restore_order[k].has_saved) {
                        continue;
                    }
                    for (size_t s = 0; s < g_saved_window_count; s++) {
                        SavedWindow *saved = &g_saved_windows[s];
                        if (!saved->used &&
                            saved_app_matches(saved, restore_order[k].app_id) &&
                            strcmp(saved->title, restore_order[k].title) == 0) {
                            saved->used = true;
                            restore_order[k].saved_index = s;
                            restore_order[k].has_saved = true;
                            break;
                        }
                    }
                }
                /* Pass 3: fallback match by pid (guarded against recycled PIDs). */
                for (size_t k = 0; k < restore_count; k++) {
                    if (!restore_order[k].eligible ||
                        restore_order[k].has_saved) {
                        continue;
                    }
                    pid_t pid = list.windows[restore_order[k].list_index].pid;
                    for (size_t s = 0; s < g_saved_window_count; s++) {
                        SavedWindow *saved = &g_saved_windows[s];
                        if (!saved->used &&
                            saved_pid_matches_app(saved, pid,
                                                  restore_order[k].app_id)) {
                            saved->used = true;
                            restore_order[k].saved_index = s;
                            restore_order[k].has_saved = true;
                            break;
                        }
                    }
                }
                /* Pass 4: fallback match by app_id across reboots. */
                for (size_t k = 0; k < restore_count; k++) {
                    if (!restore_order[k].eligible ||
                        restore_order[k].has_saved) {
                        continue;
                    }
                    for (size_t s = 0; s < g_saved_window_count; s++) {
                        SavedWindow *saved = &g_saved_windows[s];
                        if (!saved->used &&
                            saved_app_matches(saved, restore_order[k].app_id)) {
                            saved->used = true;
                            restore_order[k].saved_index = s;
                            restore_order[k].has_saved = true;
                            break;
                        }
                    }
                }
                qsort(restore_order, restore_count, sizeof(*restore_order),
                      compare_restore_order);
            }
        }
        size_t iter_count = restore_order != NULL ? restore_count : list.count;
        for (size_t order_idx = 0; order_idx < iter_count; order_idx++) {
            size_t i = restore_order != NULL
                           ? restore_order[order_idx].list_index
                           : order_idx;
            uint32_t window_id = list.windows[i].window_id;
            if (find_node_anywhere(daemon, window_id, NULL) != NULL) {
                continue;
            }
            if (find_node_by_ax_element(daemon, list.windows[i].element,
                                        NULL) != NULL) {
                continue;
            }
            if (scratchpad_find_by_window_id(daemon, window_id) >= 0 ||
                scratchpad_find_by_ax(daemon, list.windows[i].element) >= 0) {
                continue;
            }
            if (ignored_cache_contains(daemon, window_id)) {
                continue;
            }

            RuleState rule_state = RULE_STATE_NONE;
            int rule_desktop = -1;
            resolve_window_rule(daemon, list.windows[i].pid,
                                list.windows[i].element, &rule_state,
                                &rule_desktop);
            if (rule_state == RULE_STATE_IGNORE) {
                if (!ignored_cache_add(daemon, window_id)) {
                    need_retry = true;
                }
                continue;
            }

            bool floating = false;
            if (rule_state == RULE_STATE_FLOATING) {
                floating = true;
            } else if (rule_state == RULE_STATE_TILED) {
                floating = false;
            } else if (rule_state == RULE_STATE_NONE) {
                AxWindowKind kind =
                    ax_classify_window(list.windows[i].element);
                if (kind == AX_WIN_INVALID) {
                    need_retry = true;
                    if (retry_delay > FAST_RETRY_SYNC_DELAY_SEC) {
                        retry_delay = FAST_RETRY_SYNC_DELAY_SEC;
                    }
                    continue;
                }
                if (kind == AX_WIN_UNKNOWN) {
                    need_retry = true;
                    if (retry_delay > FAST_RETRY_SYNC_DELAY_SEC) {
                        retry_delay = FAST_RETRY_SYNC_DELAY_SEC;
                    }
                    continue;
                }
                if (kind == AX_WIN_DIALOG_OR_POPUP) {
                    if (!ignored_cache_add(daemon, window_id)) {
                        need_retry = true;
                    }
                    continue;
                }
                floating = kind == AX_WIN_NON_RESIZABLE;
            }

            int target_index = rule_desktop >= 0 ? rule_desktop
                                                 : daemon->active_desktop;
            if (target_index < 0 || target_index >= DESKTOP_COUNT) {
                target_index = daemon->active_desktop;
            }

            bool have_saved = false;
            bool saved_has_frame = false;
            double saved_weight = 1.0;
            TreeRect saved_frame = {0.0, 0.0, 0.0, 0.0};
            if (daemon->restoring_state) {
                SavedWindow *saved = NULL;
                if (restore_order != NULL) {
                    if (restore_order[order_idx].has_saved) {
                        saved = &g_saved_windows[restore_order[order_idx].saved_index];
                    }
                } else {
                    char window_title[256];
                    window_title[0] = '\0';
                    (void)ax_get_window_title(list.windows[i].element,
                                              window_title, sizeof(window_title));
                    char window_app_id[128];
                    resolve_app_id(list.windows[i].pid, window_app_id,
                                   sizeof(window_app_id));
                    saved = find_saved_window(list.windows[i].pid,
                                              window_app_id, window_title);
                }
                if (saved != NULL) {
                    saved->used = true;
                    have_saved = true;
                    target_index = saved->desktop;
                    if (target_index < 0 || target_index >= DESKTOP_COUNT) {
                        target_index = daemon->active_desktop;
                    }
                    floating = saved->floating;
                    saved_has_frame = saved->has_saved_frame;
                    saved_frame = saved->saved_frame;
                    saved_weight =
                        saved->stack_weight > 0.0 ? saved->stack_weight : 1.0;
                } else {
                    double rx = 0.0;
                    double ry = 0.0;
                    double rw = 0.0;
                    double rh = 0.0;
                    if (ax_get_window_frame(list.windows[i].element,
                                            &rx, &ry, &rw, &rh) &&
                        ax_is_point_in_park_zone(&daemon->park_cfg,
                                                 rx, ry, 8.0)) {
                        target_index = daemon->active_desktop;
                        if (target_index < 0 ||
                            target_index >= DESKTOP_COUNT) {
                            target_index = 0;
                        }
                    }
                }
            }
            Desktop *desktop = &daemon->desktops[target_index];

            TreeRect float_rect;
            bool have_float_rect = false;
            if (floating) {
                if (have_saved && saved_has_frame) {
                    float_rect = saved_frame;
                    have_float_rect = true;
                } else {
                    double fx = 0.0;
                    double fy = 0.0;
                    double fw = 0.0;
                    double fh = 0.0;
                    if (ax_get_window_frame(list.windows[i].element,
                                            &fx, &fy, &fw, &fh)) {
                        float_rect.x = fx;
                        float_rect.y = fy;
                        float_rect.width = fw;
                        float_rect.height = fh;
                        have_float_rect = true;
                    }
                }
            }

            Node *target = desktop_insert_target(desktop);
            Node *leaf = insert_window(daemon, desktop, target, window_id,
                                       list.windows[i].element, floating,
                                       have_float_rect ? &float_rect : NULL);
            if (leaf == NULL) {
                need_retry = true;
                continue;
            }
            observe_window(daemon, window_id, list.windows[i].pid,
                           list.windows[i].element);
            TrackedWindow *tracked = tracked_get(daemon, window_id);
            if (tracked != NULL) {
                if (have_saved) {
                    leaf->stack_weight = saved_weight;
                    if (saved_has_frame) {
                        tracked->saved_frame = saved_frame;
                        tracked->has_saved_frame = true;
                        tracked->is_hidden = floating;
                    } else {
                        tracked->has_saved_frame = false;
                        tracked->is_hidden = false;
                    }
                } else {
                    if (floating && have_float_rect) {
                        tracked->saved_frame = float_rect;
                        tracked->has_saved_frame = true;
                    }
                    tracked->is_hidden = false;
                }
            }
            desktop_set_focus(desktop, window_id);
            if (target_index != daemon->active_desktop) {
                if (!move_node_hidden(daemon, leaf)) {
                    need_retry = true;
                }
            } else {
                last_added_id = window_id;
            }
            changed = true;
        }
    }

    free(restore_order);
    ax_window_list_destroy(&list);
    daemon->syncing = false;

    if (changed) {
        update_active_desktop(daemon);
        if (last_added_id != 0 &&
            count_tiling_leaves(daemon->desktops[daemon->active_desktop].tree.root) >= 2 &&
            active_desktop_has_min_size_overflow(daemon)) {
            CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
            if (now - daemon->last_warn_time >= WARNING_PASSIVE_INTERVAL_SEC) {
                daemon->last_warn_time = now;
                broadcast_warning(daemon, "Try another layout");
            }
        }
        if (!initial) {
            uint32_t focus_id = last_added_id;
            if (focus_id == 0 && removed_active_focus) {
                focus_id = daemon->desktops[daemon->active_desktop].focused_window_id;
            }
            if (focus_id != 0) {
                Node *focused = tree_find_window(&daemon->desktops[daemon->active_desktop].tree,
                                                 focus_id);
                if (focused != NULL && focused->ax_ref != NULL) {
                    focus_window(daemon, (AXUIElementRef)focused->ax_ref);
                }
            }
        }
        broadcast_status(daemon);
        state_save(daemon);
    }
    if (need_retry) {
        request_retry_sync(daemon, retry_delay);
    } else if (!daemon->in_retry_sync && !daemon->retry_needed &&
               daemon->retry_sync_timer == NULL) {
        daemon->retry_sync_attempts = 0;
    }
    return true;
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
        (void)sync_windows(daemon, false);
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
                scratchpad_clear_slot(daemon, sp_slot);
                if (find_node_anywhere(daemon, sp_wid, NULL) == NULL) {
                    tracked_remove(daemon, sp_wid);
                }
                record_window_destroyed(daemon, sp_pid);
                cancel_pending_focus_for_destroy(daemon, sp_pid, sp_wid);
                if (was_visible) {
                    ensure_active_focus_after_change(daemon, sp_wid);
                }
                return;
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

static int tokenize_command(char *line, char *argv[], int max_args)
{
    int argc = 0;
    char *cursor = line;
    while (*cursor != '\0') {
        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n') {
            cursor++;
        }
        if (*cursor == '\0') {
            break;
        }
        if (argc >= max_args) {
            return -1;
        }
        argv[argc++] = cursor;
        while (*cursor != '\0' && *cursor != ' ' && *cursor != '\t' &&
               *cursor != '\r' && *cursor != '\n') {
            cursor++;
        }
        if (*cursor != '\0') {
            *cursor = '\0';
            cursor++;
        }
    }
    return argc;
}

static bool parse_double_arg(const char *text, double *value)
{
    if (text == NULL || *text == '\0') {
        return false;
    }
    char *end = NULL;
    errno = 0;
    double parsed = strtod(text, &end);
    if (errno != 0 || end == text || *end != '\0') {
        return false;
    }
    if (!(parsed == parsed) || parsed <= -1e12 || parsed >= 1e12) {
        return false;
    }
    *value = parsed;
    return true;
}

static bool parse_desktop_arg(const char *text, int *index)
{
    if (text == NULL || text[0] < '1' || text[0] > '9' || text[1] != '\0') {
        return false;
    }
    *index = text[0] - '1';
    return true;
}

static bool parse_park_corner_arg(const char *text, AxParkCorner *corner)
{
    if (text == NULL || corner == NULL) {
        return false;
    }
    if (strcmp(text, "bottom-right") == 0) {
        *corner = AX_PARK_BOTTOM_RIGHT;
    } else if (strcmp(text, "bottom-left") == 0) {
        *corner = AX_PARK_BOTTOM_LEFT;
    } else if (strcmp(text, "outer-right") == 0) {
        *corner = AX_PARK_OUTER_RIGHT;
    } else if (strcmp(text, "outer-left") == 0) {
        *corner = AX_PARK_OUTER_LEFT;
    } else {
        return false;
    }
    return true;
}

static const char *park_corner_name(AxParkCorner corner)
{
    switch (corner) {
    case AX_PARK_BOTTOM_RIGHT:
        return "bottom-right";
    case AX_PARK_BOTTOM_LEFT:
        return "bottom-left";
    case AX_PARK_OUTER_RIGHT:
        return "outer-right";
    case AX_PARK_OUTER_LEFT:
        return "outer-left";
    default:
        return "bottom-right";
    }
}

static bool parse_park_display_arg(const char *text, int *display)
{
    if (text == NULL || text[0] == '\0' || display == NULL) {
        return false;
    }
    char *end = NULL;
    errno = 0;
    long parsed = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' ||
        parsed < 0 || parsed > 16) {
        return false;
    }
    *display = (int)parsed;
    return true;
}

static bool parse_direction_arg(const char *text, Direction *direction)
{
    if (text == NULL) {
        return false;
    }
    if (strcmp(text, "north") == 0) {
        *direction = DIR_NORTH;
    } else if (strcmp(text, "south") == 0) {
        *direction = DIR_SOUTH;
    } else if (strcmp(text, "east") == 0) {
        *direction = DIR_EAST;
    } else if (strcmp(text, "west") == 0) {
        *direction = DIR_WEST;
    } else {
        return false;
    }
    return true;
}

static void sanitize_title(const char *src, char *dst, size_t cap)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    size_t out = 0;
    if (src != NULL) {
        for (const char *cursor = src; *cursor != '\0' && out + 1 < cap;
             cursor++) {
            char c = *cursor;
            if (c == '\r' || c == '\n') {
                c = ' ';
            }
            dst[out++] = c;
        }
    }
    dst[out] = '\0';
}

static bool ensure_dir_exists(const char *path)
{
    struct stat st;
    if (mkdir(path, 0700) == 0) {
        return true;
    }
    if (errno == EEXIST && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        return true;
    }
    return false;
}

static char g_socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];

static bool resolve_bspm_dir(char *out, size_t out_size, bool ensure_dir)
{
    if (out == NULL || out_size == 0) {
        return false;
    }
    out[0] = '\0';
    const char *home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        return false;
    }
    int n = snprintf(out, out_size, "%s/Library/Application Support/bspm", home);
    if (n <= 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return false;
    }
    if (ensure_dir) {
        char dir[PATH_MAX];
        const char *subdirs[] = {
            "Library",
            "Library/Application Support",
            "Library/Application Support/bspm",
        };
        for (size_t i = 0; i < 3; i++) {
            int dn = snprintf(dir, sizeof(dir), "%s/%s", home, subdirs[i]);
            if (dn <= 0 || (size_t)dn >= sizeof(dir) || !ensure_dir_exists(dir)) {
                out[0] = '\0';
                return false;
            }
        }
    }
    struct stat st;
    if (lstat(out, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
        out[0] = '\0';
        return false;
    }
    if (ensure_dir) {
        (void)chmod(out, 0700);
    }
    return true;
}

static void resolve_state_path(char *out, size_t out_size, bool ensure_dir)
{
    if (out == NULL || out_size == 0) {
        return;
    }
    out[0] = '\0';
    char dir[PATH_MAX];
    if (!resolve_bspm_dir(dir, sizeof(dir), ensure_dir)) {
        return;
    }
    int n = snprintf(out, out_size, "%s/bspm.state", dir);
    if (n <= 0 || (size_t)n >= out_size) {
        out[0] = '\0';
    }
}

static bool resolve_socket_path(char *out, size_t out_size, bool ensure_dir)
{
    if (out == NULL || out_size == 0) {
        return false;
    }
    out[0] = '\0';
    const char *override = getenv("BSPM_SOCKET");
    if (override != NULL && override[0] != '\0') {
        int n = snprintf(out, out_size, "%s", override);
        if (n > 0 && (size_t)n < out_size) {
            return true;
        }
        out[0] = '\0';
        return false;
    }
    char dir[PATH_MAX];
    if (!resolve_bspm_dir(dir, sizeof(dir), ensure_dir)) {
        return false;
    }
    int n = snprintf(out, out_size, "%s/bspm.socket", dir);
    if (n > 0 && (size_t)n < out_size) {
        return true;
    }
    out[0] = '\0';
    return false;
}

static void state_save(Daemon *d)
{
    if (d == NULL || d->shutting_down || d->restoring_state) {
        return;
    }
    char state_path[PATH_MAX];
    resolve_state_path(state_path, sizeof(state_path), true);
    if (state_path[0] == '\0') {
        return;
    }
    char temp_path[PATH_MAX];
    int written = snprintf(temp_path, sizeof(temp_path), "%s.tmp.%ld",
                           state_path, (long)getpid());
    if (written <= 0 || (size_t)written >= sizeof(temp_path)) {
        return;
    }
    int fd = open(temp_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        return;
    }
    (void)fchmod(fd, 0600);
    FILE *fp = fdopen(fd, "w");
    if (fp == NULL) {
        close(fd);
        (void)unlink(temp_path);
        return;
    }

    bool ok = true;
    if (fprintf(fp, "BSPM_STATE 2\n") < 0 ||
        fprintf(fp, "active %d\n", d->active_desktop + 1) < 0 ||
        fprintf(fp, "layout %s\n",
                d->layout_mode == TREE_LAYOUT_MASTER_STACK
                    ? "master_stack"
                    : "bsp") < 0 ||
        fprintf(fp, "master_ratio %.6f\n", d->master_ratio) < 0 ||
        fprintf(fp, "park_corner %s\n",
                park_corner_name(d->park_cfg.corner)) < 0 ||
        fprintf(fp, "park_display %d\n",
                d->park_cfg.display_index) < 0) {
        ok = false;
    }
    if (ok && fprintf(fp, "top_padding %.1f\n", d->top_padding_default) < 0) {
        ok = false;
    }
    if (ok && d->has_top_padding_builtin &&
        fprintf(fp, "top_padding_builtin %.1f\n", d->top_padding_builtin) < 0) {
        ok = false;
    }
    if (ok && d->has_top_padding_external &&
        fprintf(fp, "top_padding_external %.1f\n", d->top_padding_external) < 0) {
        ok = false;
    }
    if (ok && fprintf(fp, "focus_follows_mouse %d\n",
                      d->focus_follows_mouse ? 1 : 0) < 0) {
        ok = false;
    }

    for (int desktop_index = 0; ok && desktop_index < DESKTOP_COUNT;
         desktop_index++) {
        WindowIdList leaves;
        leaves.items = NULL;
        leaves.count = 0;
        leaves.capacity = 0;
        collect_leaf_ids_walk(d->desktops[desktop_index].tree.root, &leaves);
        for (size_t i = 0; ok && i < leaves.count; i++) {
            uint32_t window_id = leaves.items[i];
            const TrackedWindow *tracked = tracked_get(d, window_id);
            Node *node = tree_find_window(&d->desktops[desktop_index].tree,
                                          window_id);
            if (tracked == NULL || node == NULL) {
                continue;
            }
            char title[256];
            title[0] = '\0';
            if (node->ax_ref != NULL) {
                (void)ax_get_window_title((AXUIElementRef)node->ax_ref,
                                          title, sizeof(title));
            }
            char clean_title[256];
            sanitize_title(title, clean_title, sizeof(clean_title));
            double weight =
                node->stack_weight > 0.0 ? node->stack_weight : 1.0;
            char app_id[128];
            resolve_app_id(tracked->pid, app_id, sizeof(app_id));
            char app_id_enc[384];
            encode_state_token(app_id, app_id_enc, sizeof(app_id_enc));
            if (fprintf(fp,
                        "win %d %s %d %d %.6f %d %.1f %.1f %.1f %.1f %s\n",
                        (int)tracked->pid, app_id_enc, desktop_index + 1,
                        node->floating ? 1 : 0, weight,
                        tracked->has_saved_frame ? 1 : 0,
                        tracked->saved_frame.x, tracked->saved_frame.y,
                        tracked->saved_frame.width,
                        tracked->saved_frame.height, clean_title) < 0) {
                ok = false;
            }
        }
        free(leaves.items);
    }

    if (ok && fflush(fp) != 0) {
        ok = false;
    }
    if (fclose(fp) != 0) {
        ok = false;
    }
    if (!ok) {
        (void)unlink(temp_path);
        return;
    }
    if (rename(temp_path, state_path) != 0) {
        (void)unlink(temp_path);
    }
}

static void state_load(Daemon *d)
{
    if (d == NULL) {
        return;
    }
    g_saved_window_count = 0;
    char state_path[PATH_MAX];
    resolve_state_path(state_path, sizeof(state_path), false);
    FILE *fp = NULL;
    if (state_path[0] != '\0') {
        int state_fd = open(state_path, O_RDONLY | O_NOFOLLOW);
        if (state_fd >= 0) {
            fp = fdopen(state_fd, "r");
            if (fp == NULL) {
                close(state_fd);
            }
        }
    }
    if (fp == NULL) {
        return;
    }
    char line[1024];
    int state_version = 0;
    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return;
    }
    if (strncmp(line, "BSPM_STATE 2", 12) == 0 &&
        (line[12] == '\0' || line[12] == '\n' || line[12] == '\r')) {
        state_version = 2;
    } else if (strncmp(line, "BSPM_STATE 1", 12) == 0 &&
               (line[12] == '\0' || line[12] == '\n' || line[12] == '\r')) {
        state_version = 1;
    } else {
        fclose(fp);
        return;
    }

    while (fgets(line, sizeof(line), fp) != NULL) {
        char *newline = strpbrk(line, "\r\n");
        if (newline != NULL) {
            *newline = '\0';
        }
        if (line[0] == '\0') {
            continue;
        }
        if (strncmp(line, "active ", 7) == 0) {
            int desktop = -1;
            if (parse_desktop_arg(line + 7, &desktop)) {
                d->active_desktop = desktop;
            }
        } else if (strncmp(line, "layout ", 7) == 0) {
            if (strcmp(line + 7, "bsp") == 0) {
                d->layout_mode = TREE_LAYOUT_BSP;
            } else if (strcmp(line + 7, "master_stack") == 0) {
                d->layout_mode = TREE_LAYOUT_MASTER_STACK;
            }
        } else if (strncmp(line, "master_ratio ", 13) == 0) {
            double ratio = 0.0;
            if (parse_double_arg(line + 13, &ratio) &&
                ratio >= 0.25 && ratio <= 0.75) {
                d->master_ratio = ratio;
            }
        } else if (strncmp(line, "park_corner ", 12) == 0) {
            AxParkCorner corner;
            if (parse_park_corner_arg(line + 12, &corner)) {
                d->park_cfg.corner = corner;
            }
        } else if (strncmp(line, "park_display ", 13) == 0) {
            int display = 0;
            if (parse_park_display_arg(line + 13, &display)) {
                d->park_cfg.display_index = display;
            }
        } else if (strncmp(line, "top_padding ", 12) == 0) {
            double pad = 0.0;
            if (parse_double_arg(line + 12, &pad) && pad >= 0.0) {
                d->top_padding_default = pad;
            }
        } else if (strncmp(line, "top_padding_builtin ", 20) == 0) {
            double pad = 0.0;
            if (parse_double_arg(line + 20, &pad) && pad >= 0.0) {
                d->top_padding_builtin = pad;
                d->has_top_padding_builtin = true;
            }
        } else if (strncmp(line, "top_padding_external ", 21) == 0) {
            double pad = 0.0;
            if (parse_double_arg(line + 21, &pad) && pad >= 0.0) {
                d->top_padding_external = pad;
                d->has_top_padding_external = true;
            }
        } else if (strncmp(line, "focus_follows_mouse ", 20) == 0) {
            if (strcmp(line + 20, "1") == 0 || strcmp(line + 20, "on") == 0 ||
                strcmp(line + 20, "true") == 0) {
                d->focus_follows_mouse = true;
            } else if (strcmp(line + 20, "0") == 0 ||
                       strcmp(line + 20, "off") == 0 ||
                       strcmp(line + 20, "false") == 0) {
                d->focus_follows_mouse = false;
            }
        } else if (strncmp(line, "win ", 4) == 0) {
            if (g_saved_window_count >= MAX_TRACKED) {
                continue;
            }
            int pid = 0;
            int desktop = 0;
            int floating = 0;
            int has_saved = 0;
            int consumed = 0;
            double weight = 0.0;
            double sx = 0.0;
            double sy = 0.0;
            double sw = 0.0;
            double sh = 0.0;
            char app_id_enc[384];
            app_id_enc[0] = '\0';
            int matched = 0;
            int expected = 0;
            if (state_version == 2) {
                expected = 10;
                matched = sscanf(
                    line, "win %d %383s %d %d %lf %d %lf %lf %lf %lf%n",
                    &pid, app_id_enc, &desktop, &floating, &weight, &has_saved,
                    &sx, &sy, &sw, &sh, &consumed);
            } else {
                expected = 9;
                matched = sscanf(
                    line, "win %d %d %d %lf %d %lf %lf %lf %lf%n",
                    &pid, &desktop, &floating, &weight, &has_saved,
                    &sx, &sy, &sw, &sh, &consumed);
            }
            if (matched != expected || consumed <= 0 || pid <= 0 ||
                desktop < 1 || desktop > DESKTOP_COUNT ||
                (floating != 0 && floating != 1) ||
                (has_saved != 0 && has_saved != 1) || !(weight > 0.0)) {
                continue;
            }
            SavedWindow *saved = &g_saved_windows[g_saved_window_count];
            memset(saved, 0, sizeof(*saved));
            saved->pid = (pid_t)pid;
            if (state_version == 2) {
                decode_state_token(app_id_enc, saved->app_id,
                                   sizeof(saved->app_id));
            }
            saved->desktop = desktop - 1;
            saved->floating = floating != 0;
            saved->has_saved_frame = has_saved != 0;
            saved->used = false;
            saved->stack_weight = weight;
            saved->saved_frame.x = sx;
            saved->saved_frame.y = sy;
            saved->saved_frame.width = sw;
            saved->saved_frame.height = sh;
            const char *title_start = line + consumed;
            if (*title_start == ' ') {
                title_start++;
            }
            size_t title_len = strlen(title_start);
            if (title_len >= sizeof(saved->title)) {
                title_len = sizeof(saved->title) - 1;
            }
            memcpy(saved->title, title_start, title_len);
            saved->title[title_len] = '\0';
            g_saved_window_count++;
        }
    }
    fclose(fp);
    apply_effective_top_padding(d);
    sync_ffm_timer(d);
    d->applied_desktop = d->active_desktop;
}

static bool resolve_target_node(Daemon *daemon, Desktop *desktop, Node *current,
                                const char *arg, Node **target)
{
    if (strcmp(arg, "biggest") == 0) {
        *target = tree_biggest(&desktop->tree);
        return *target != NULL;
    }
    if (strcmp(arg, "last") == 0) {
        if (desktop->last_focused_window_id == 0 ||
            (current != NULL &&
             desktop->last_focused_window_id == current->window_id)) {
            return false;
        }
        *target = tree_find_window(&desktop->tree,
                                   desktop->last_focused_window_id);
        return *target != NULL && node_is_leaf(*target);
    }
    Direction direction;
    if (!parse_direction_arg(arg, &direction)) {
        return false;
    }
    *target = tree_neighbor(&desktop->tree, current, direction);
    (void)daemon;
    return *target != NULL;
}

static void reconfigure_displays(Daemon *daemon)
{
    cancel_display_reconfig_timer(daemon);
    cancel_switch_timer(daemon);
    cancel_resize_timer(daemon);
    cancel_move_timer(daemon);
    cancel_retry_sync_timer(daemon);
    cancel_focus_guard_timers(daemon);
    daemon->retry_sync_attempts = 0;
    daemon->retry_needed = false;
    daemon->ffm_has_last_pos = false;
    update_screen_bounds(daemon);
    apply_effective_top_padding(daemon);
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        daemon->desktops[i].tree.bounds = daemon->screen_rect;
    }
    ax_batch_begin();
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        if (i != daemon->active_desktop) {
            apply_desktop_frames(daemon, i, false);
        }
    }
    apply_desktop_frames(daemon, daemon->active_desktop, true);
    scratchpad_on_display_reconfig(daemon);
    ax_batch_end();
    daemon->applied_desktop = daemon->active_desktop;
    daemon->last_apply_time = CFAbsoluteTimeGetCurrent();
}

static void apply_desktop_transition(Daemon *d)
{
    if (d == NULL) {
        return;
    }
    ax_batch_begin();
    if (d->applied_desktop >= 0 && d->applied_desktop < DESKTOP_COUNT &&
        d->applied_desktop != d->active_desktop) {
        apply_desktop_frames(d, d->applied_desktop, false);
    }
    apply_desktop_frames(d, d->active_desktop, true);
    Node *focused = desktop_focused_node(&d->desktops[d->active_desktop]);
    if (focused != NULL && focused->ax_ref != NULL &&
        !ax_window_is_minimized((AXUIElementRef)focused->ax_ref)) {
        focus_window(d, (AXUIElementRef)focused->ax_ref);
    }
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    d->ignore_layout_events_until = now + LAYOUT_EVENT_COOLDOWN_SEC;
    d->self_apply_guard_until = now + SELF_APPLY_GUARD_SEC;
    d->applied_desktop = d->active_desktop;
    d->last_apply_time = now;
    ax_batch_end();
    state_save(d);
}

static void cancel_switch_timer(Daemon *d)
{
    if (d == NULL) {
        return;
    }
    if (d->switch_timer != NULL) {
        CFRunLoopTimerInvalidate(d->switch_timer);
        CFRelease(d->switch_timer);
        d->switch_timer = NULL;
    }
    d->switch_pending = false;
}

static void desktop_switch_timer_cb(CFRunLoopTimerRef timer, void *info)
{
    (void)timer;
    Daemon *d = (Daemon *)info;
    if (d == NULL) {
        return;
    }
    CFRunLoopTimerRef old_timer = d->switch_timer;
    d->switch_timer = NULL;
    if (old_timer != NULL) {
        CFRunLoopTimerInvalidate(old_timer);
        CFRelease(old_timer);
    }
    d->switch_pending = false;
    if (d->active_desktop != d->applied_desktop) {
        apply_desktop_transition(d);
        broadcast_status(d);
    }
}

static void schedule_switch_timer(Daemon *d, CFAbsoluteTime fire_date)
{
    if (d == NULL) {
        return;
    }
    if (d->switch_timer != NULL && CFRunLoopTimerIsValid(d->switch_timer)) {
        CFRunLoopTimerSetNextFireDate(d->switch_timer, fire_date);
        return;
    }
    if (d->switch_timer != NULL) {
        CFRunLoopTimerInvalidate(d->switch_timer);
        CFRelease(d->switch_timer);
        d->switch_timer = NULL;
    }
    CFRunLoopTimerContext context = {0, d, NULL, NULL, NULL};
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(kCFAllocatorDefault,
                                                   fire_date,
                                                   0.0,
                                                   0.0,
                                                   0,
                                                   desktop_switch_timer_cb,
                                                   &context);
    if (timer == NULL) {
        d->switch_pending = false;
        if (d->active_desktop != d->applied_desktop) {
            apply_desktop_transition(d);
            broadcast_status(d);
        }
        return;
    }
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopCommonModes);
    d->switch_timer = timer;
}

static void flush_pending_desktop_switch(Daemon *d)
{
    if (d == NULL) {
        return;
    }
    cancel_switch_timer(d);
    if (d->active_desktop != d->applied_desktop) {
        apply_desktop_transition(d);
    }
}

static void switch_desktop(Daemon *daemon, int target)
{
    if (daemon == NULL || target < 0 || target >= DESKTOP_COUNT) {
        return;
    }
    if (target == daemon->active_desktop) {
        return;
    }
    daemon->last_desktop = daemon->active_desktop;
    daemon->active_desktop = target;
    broadcast_status(daemon);

    if (daemon->active_desktop == daemon->applied_desktop) {
        cancel_switch_timer(daemon);
        return;
    }

    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (!daemon->switch_pending &&
        (now - daemon->last_apply_time) >= DESKTOP_SWITCH_COOLDOWN_SEC) {
        apply_desktop_transition(daemon);
        return;
    }

    daemon->switch_pending = true;
    schedule_switch_timer(daemon, now + DESKTOP_SWITCH_COALESCE_SEC);
}

static bool repark_hidden_walk(Daemon *daemon, Node *node)
{
    if (node == NULL) {
        return true;
    }
    if (!node_is_leaf(node)) {
        bool first_ok = repark_hidden_walk(daemon, node->first_child);
        bool second_ok = repark_hidden_walk(daemon, node->second_child);
        return first_ok && second_ok;
    }
    TrackedWindow *tracked = tracked_get(daemon, node->window_id);
    if (!node->hidden && (tracked == NULL || !tracked->is_hidden)) {
        return true;
    }
    if (node->ax_ref == NULL) {
        request_retry_sync(daemon, RETRY_SYNC_DELAY_SEC);
        return false;
    }
    AXUIElementRef ax_ref = (AXUIElementRef)node->ax_ref;
    if (ax_window_is_minimized(ax_ref)) {
        return true;
    }
    double wx = 0.0;
    double wy = 0.0;
    double ww = 0.0;
    double wh = 0.0;
    if (ax_get_window_frame(ax_ref, &wx, &wy, &ww, &wh) &&
        ax_is_point_in_park_zone(&daemon->park_cfg, wx, wy, 8.0)) {
        node->hidden = true;
        if (tracked != NULL) {
            tracked->is_hidden = true;
        }
        return true;
    }
    return move_node_hidden(daemon, node);
}

static bool repark_hidden_windows(Daemon *daemon)
{
    bool ok = true;
    ax_batch_begin();
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        if (!repark_hidden_walk(daemon, daemon->desktops[i].tree.root)) {
            ok = false;
        }
    }
    for (int s = 0; s < SCRATCHPAD_SLOTS; s++) {
        if (daemon->scratchpads[s].window_id != 0 &&
            !daemon->scratchpads[s].visible) {
            if (!scratchpad_park_slot(daemon, s)) {
                ok = false;
            }
        }
    }
    ax_batch_end();
    if (!ok) {
        request_retry_sync(daemon, RETRY_SYNC_DELAY_SEC);
    }
    return ok;
}

static bool repark_inactive_desktop_walk(Daemon *daemon, Node *node)
{
    if (node == NULL) {
        return true;
    }
    if (!node_is_leaf(node)) {
        bool first_ok = repark_inactive_desktop_walk(daemon, node->first_child);
        bool second_ok = repark_inactive_desktop_walk(daemon, node->second_child);
        return first_ok && second_ok;
    }
    if (node->ax_ref == NULL) {
        request_retry_sync(daemon, RETRY_SYNC_DELAY_SEC);
        return false;
    }
    AXUIElementRef ax_ref = (AXUIElementRef)node->ax_ref;
    if (ax_window_is_minimized(ax_ref)) {
        return true;
    }
    double wx = 0.0;
    double wy = 0.0;
    double ww = 0.0;
    double wh = 0.0;
    if (ax_get_window_frame(ax_ref, &wx, &wy, &ww, &wh) &&
        ax_is_point_in_park_zone(&daemon->park_cfg, wx, wy, 8.0)) {
        node->hidden = true;
        TrackedWindow *tracked = tracked_get(daemon, node->window_id);
        if (tracked != NULL) {
            tracked->is_hidden = true;
        }
        return true;
    }
    return move_node_hidden(daemon, node);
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
        return;
    }
    if (daemon_display_unavailable(d)) {
        d->retry_needed = false;
        return;
    }
    if (ax_pending_eui_restore_count() > 0) {
        (void)ax_flush_pending_eui_restores();
    }
    d->retry_sync_attempts++;
    d->in_retry_sync = true;
    d->retry_needed = false;

    (void)sync_windows(d, false);
    bool ok = apply_desktop_frames(d, d->active_desktop, true);
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        if (i == d->active_desktop) {
            continue;
        }
        if (!repark_inactive_desktop_walk(d,
                                          d->desktops[i].tree.root)) {
            ok = false;
        }
    }
    d->in_retry_sync = false;

    if (d->retry_needed || !ok) {
        d->retry_needed = true;
        if (d->retry_sync_attempts < MAX_RETRY_SYNC_ATTEMPTS) {
            request_retry_sync(d, retry_backoff_delay(d->retry_sync_attempts));
        } else {
            d->retry_needed = false;
            cancel_retry_sync_timer(d);
        }
    } else {
        d->retry_needed = false;
        d->retry_sync_attempts = 0;
        cancel_retry_sync_timer(d);
    }
}

static bool resize_focused_node(Daemon *daemon, Desktop *desktop, Node *leaf,
                                const char *edge, double dx, double dy,
                                Node **out_ancestor, double *out_prev_ratio)
{
    bool horizontal = strcmp(edge, "left") == 0 || strcmp(edge, "right") == 0;
    bool vertical = strcmp(edge, "top") == 0 || strcmp(edge, "bottom") == 0;
    if (!horizontal && !vertical) {
        return false;
    }
    if (leaf == NULL || !node_is_leaf(leaf) || leaf->floating) {
        return false;
    }

    SplitType wanted = horizontal ? SPLIT_HORIZONTAL : SPLIT_VERTICAL;
    Node *ancestor = leaf->parent;
    while (ancestor != NULL &&
           (ancestor->split_type != wanted ||
            count_tiling_leaves(ancestor->first_child) == 0 ||
            count_tiling_leaves(ancestor->second_child) == 0)) {
        ancestor = ancestor->parent;
    }
    if (ancestor == NULL) {
        return false;
    }

    double span = horizontal ? ancestor->rect.width : ancestor->rect.height;
    if (!(span > 0.0)) {
        return false;
    }

    Node *child = leaf;
    while (child != NULL && child->parent != ancestor) {
        child = child->parent;
    }
    if (child == NULL) {
        return false;
    }
    bool in_first = ancestor->first_child == child;
    double growth;
    if (horizontal) {
        growth = strcmp(edge, "left") == 0 ? -dx : dx;
    } else {
        growth = strcmp(edge, "top") == 0 ? -dy : dy;
    }
    double delta = (in_first ? growth : -growth) / span;

    if (out_ancestor != NULL) {
        *out_ancestor = ancestor;
    }
    if (out_prev_ratio != NULL) {
        *out_prev_ratio = ancestor->split_ratio;
    }

    FloatSnapshot snapshot;
    snapshot_init(&snapshot);
    capture_floating(&desktop->tree, &snapshot);
    bool ok = tree_resize(&desktop->tree, ancestor, delta);
    restore_floating(&desktop->tree, &snapshot);
    snapshot_free(&snapshot);
    (void)daemon;
    return ok;
}

static Node *nth_tiling_leaf(Node *node, size_t *seen, size_t wanted)
{
    if (node == NULL) {
        return NULL;
    }
    if (node_is_leaf(node)) {
        if (node->floating) {
            return NULL;
        }
        size_t index = (*seen)++;
        return index == wanted ? node : NULL;
    }
    Node *found = nth_tiling_leaf(node->first_child, seen, wanted);
    if (found != NULL) {
        return found;
    }
    return nth_tiling_leaf(node->second_child, seen, wanted);
}

static double master_stack_usable_height(const Tree *tree,
                                         size_t stack_count)
{
    double gap = tree->window_gap < 0.0 ? 0.0 : tree->window_gap;
    double padding = tree->top_padding;
    if (padding < 0.0) {
        padding = 0.0;
    }
    if (padding > tree->bounds.height) {
        padding = tree->bounds.height;
    }
    double available_h = tree->bounds.height - padding;
    double half_gap = gap * 0.5;
    double inset_y =
        half_gap < available_h * 0.5 ? half_gap : available_h * 0.5;
    double usable_h = available_h - 2.0 * inset_y;
    if (usable_h < 0.0) {
        usable_h = 0.0;
    }
    if (stack_count > 1) {
        usable_h -= gap * (double)(stack_count - 1);
    }
    if (usable_h < 0.0) {
        usable_h = 0.0;
    }
    return usable_h;
}

static double master_stack_usable_width(const Tree *tree)
{
    double gap = tree->window_gap < 0.0 ? 0.0 : tree->window_gap;
    double inset_x = gap * 0.5;
    if (inset_x > tree->bounds.width * 0.5) {
        inset_x = tree->bounds.width * 0.5;
    }
    double usable_w = tree->bounds.width - 2.0 * inset_x;
    return usable_w > 0.0 ? usable_w : 0.0;
}

static Node *select_vertical_resize_target(Daemon *daemon, Desktop *desktop)
{
    if (count_tiling_leaves(desktop->tree.root) < 2) {
        return NULL;
    }
    Node *focused = NULL;
    if (desktop->focused_window_id != 0) {
        Node *candidate =
            tree_find_window(&desktop->tree, desktop->focused_window_id);
        if (candidate != NULL && node_is_leaf(candidate) &&
            !candidate->floating && !candidate->hidden) {
            focused = candidate;
        }
    }
    if (daemon->layout_mode == TREE_LAYOUT_MASTER_STACK) {
        Node *master = first_tiling_leaf(desktop->tree.root);
        if (focused != NULL && focused != master) {
            return focused;
        }
        size_t seen = 0;
        return nth_tiling_leaf(desktop->tree.root, &seen, 1);
    }
    if (focused != NULL) {
        return focused;
    }
    return first_tiling_leaf(desktop->tree.root);
}

static void capture_ratio_snapshot_walk(Node *node, RatioSnapshot *snapshot)
{
    if (node == NULL || node_is_leaf(node)) {
        return;
    }
    if (snapshot->count < MAX_RATIO_SNAPSHOT) {
        snapshot->entries[snapshot->count].node = node;
        snapshot->entries[snapshot->count].ratio = node->split_ratio;
        snapshot->count++;
    }
    capture_ratio_snapshot_walk(node->first_child, snapshot);
    capture_ratio_snapshot_walk(node->second_child, snapshot);
}

static void capture_ratio_snapshot(Node *root, RatioSnapshot *snapshot)
{
    snapshot->count = 0;
    capture_ratio_snapshot_walk(root, snapshot);
}

static void restore_ratio_snapshot(const RatioSnapshot *snapshot)
{
    for (size_t i = 0; i < snapshot->count; i++) {
        if (snapshot->entries[i].node != NULL) {
            snapshot->entries[i].node->split_ratio =
                snapshot->entries[i].ratio;
        }
    }
}

static void cancel_resize_timer(Daemon *d)
{
    if (d == NULL) {
        return;
    }
    if (d->resize_sync_timer != NULL) {
        CFRunLoopTimerInvalidate(d->resize_sync_timer);
        CFRelease(d->resize_sync_timer);
        d->resize_sync_timer = NULL;
    }
    if (d->pending_resize_ax != NULL) {
        CFRelease(d->pending_resize_ax);
        d->pending_resize_ax = NULL;
    }
}

static void resize_sync_timer_cb(CFRunLoopTimerRef timer, void *info);

static void schedule_resize_sync_timer(Daemon *d, CFAbsoluteTime fire_date)
{
    if (d == NULL) {
        return;
    }
    if (d->resize_sync_timer != NULL &&
        CFRunLoopTimerIsValid(d->resize_sync_timer)) {
        CFRunLoopTimerSetNextFireDate(d->resize_sync_timer, fire_date);
        return;
    }
    if (d->resize_sync_timer != NULL) {
        CFRunLoopTimerInvalidate(d->resize_sync_timer);
        CFRelease(d->resize_sync_timer);
        d->resize_sync_timer = NULL;
    }
    CFRunLoopTimerContext context = {0, d, NULL, NULL, NULL};
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(kCFAllocatorDefault,
                                                   fire_date,
                                                   0.0,
                                                   0.0,
                                                   0,
                                                   resize_sync_timer_cb,
                                                   &context);
    if (timer == NULL) {
        if (d->pending_resize_ax != NULL) {
            CFRelease(d->pending_resize_ax);
            d->pending_resize_ax = NULL;
        }
        return;
    }
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    d->resize_sync_timer = timer;
}

static void move_sync_timer_cb(CFRunLoopTimerRef timer, void *info);

static void cancel_move_timer(Daemon *d)
{
    if (d == NULL) {
        return;
    }
    if (d->move_sync_timer != NULL) {
        CFRunLoopTimerInvalidate(d->move_sync_timer);
        CFRelease(d->move_sync_timer);
        d->move_sync_timer = NULL;
    }
    if (d->pending_move_ax != NULL) {
        CFRelease(d->pending_move_ax);
        d->pending_move_ax = NULL;
    }
}

static void schedule_move_sync_timer(Daemon *d, CFAbsoluteTime fire_date)
{
    if (d == NULL) {
        return;
    }
    if (d->move_sync_timer != NULL &&
        CFRunLoopTimerIsValid(d->move_sync_timer)) {
        CFRunLoopTimerSetNextFireDate(d->move_sync_timer, fire_date);
        return;
    }
    if (d->move_sync_timer != NULL) {
        CFRunLoopTimerInvalidate(d->move_sync_timer);
        CFRelease(d->move_sync_timer);
        d->move_sync_timer = NULL;
    }
    CFRunLoopTimerContext context = {0, d, NULL, NULL, NULL};
    CFRunLoopTimerRef timer =
        CFRunLoopTimerCreate(kCFAllocatorDefault, fire_date, 0.0, 0, 0,
                             move_sync_timer_cb, &context);
    if (timer == NULL) {
        if (d->pending_move_ax != NULL) {
            CFRelease(d->pending_move_ax);
            d->pending_move_ax = NULL;
        }
        return;
    }
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    d->move_sync_timer = timer;
}

static Node *find_move_snap_target(Daemon *d, AXUIElementRef element,
                                   int *desktop_index)
{
    if (d == NULL || element == NULL) {
        return NULL;
    }
    int index = -1;
    Node *node = find_node_by_ax_element(d, element, &index);
    if (node == NULL || index != d->active_desktop) {
        return NULL;
    }
    if (node->floating || node->hidden || node->ax_ref == NULL) {
        return NULL;
    }
    if (node->rect.width <= 0.0 || node->rect.height <= 0.0) {
        return NULL;
    }
    TrackedWindow *tracked = tracked_get(d, node->window_id);
    if (tracked == NULL || tracked->is_hidden) {
        return NULL;
    }
    if (ax_window_is_fullscreen(element) || ax_window_is_minimized(element)) {
        return NULL;
    }
    if (desktop_index != NULL) {
        *desktop_index = index;
    }
    return node;
}

static void handle_window_moved(Daemon *daemon, AXUIElementRef element)
{
    if (daemon == NULL || element == NULL || daemon->shutting_down ||
        daemon->restoring_state || daemon->is_applying_layout) {
        return;
    }
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (now < daemon->self_apply_guard_until) {
        return;
    }
    if (daemon->resize_sync_timer != NULL) {
        return;
    }
    if (find_move_snap_target(daemon, element, NULL) == NULL) {
        return;
    }
    if (daemon->pending_move_ax != NULL) {
        CFRelease(daemon->pending_move_ax);
    }
    daemon->pending_move_ax = (AXUIElementRef)CFRetain(element);
    schedule_move_sync_timer(daemon, now + MOVE_SNAP_DEBOUNCE_SEC);
}

static void move_sync_timer_cb(CFRunLoopTimerRef timer, void *info)
{
    Daemon *d = (Daemon *)info;
    if (d == NULL) {
        return;
    }
    CFRunLoopTimerRef old_timer = d->move_sync_timer;
    d->move_sync_timer = NULL;
    if (old_timer != NULL) {
        CFRunLoopTimerInvalidate(old_timer);
        CFRelease(old_timer);
    }
    AXUIElementRef element = d->pending_move_ax;
    d->pending_move_ax = NULL;
    if (element == NULL) {
        return;
    }
    (void)timer;

    if (d->shutting_down || d->restoring_state || d->is_applying_layout) {
        CFRelease(element);
        return;
    }
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (now < d->self_apply_guard_until || d->resize_sync_timer != NULL) {
        CFRelease(element);
        return;
    }
    if (find_move_snap_target(d, element, NULL) == NULL) {
        CFRelease(element);
        return;
    }
    /* Wait until mouse drag ends so we do not fight the cursor. */
    if (CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState,
                                 kCGMouseButtonLeft)) {
        d->pending_move_ax = element;
        schedule_move_sync_timer(d, now + MOVE_MOUSE_POLL_SEC);
        return;
    }
    Node *node = find_move_snap_target(d, element, NULL);
    if (node == NULL) {
        CFRelease(element);
        return;
    }
    double ax_x = 0.0;
    double ax_y = 0.0;
    double ax_w = 0.0;
    double ax_h = 0.0;
    if (!ax_get_window_frame(element, &ax_x, &ax_y, &ax_w, &ax_h)) {
        CFRelease(element);
        return;
    }
    double dx = fabs(ax_x - node->rect.x);
    double dy = fabs(ax_y - node->rect.y);
    if (dx <= MOVE_SNAP_TOLERANCE_PX && dy <= MOVE_SNAP_TOLERANCE_PX) {
        CFRelease(element);
        return;
    }

    CGRect target = CGRectMake(node->rect.x, node->rect.y,
                               node->rect.width, node->rect.height);
    d->is_applying_layout = true;
    d->self_apply_guard_until = CFAbsoluteTimeGetCurrent() + SELF_APPLY_GUARD_SEC;
    ax_batch_begin();
    (void)ax_move_resize(element, target);
    ax_batch_end();
    d->self_apply_guard_until = CFAbsoluteTimeGetCurrent() + SELF_APPLY_GUARD_SEC;
    d->is_applying_layout = false;

    if (now - d->last_move_warn_time >= MOVE_WARN_COOLDOWN_SEC) {
        d->last_move_warn_time = now;
        broadcast_warning(d, "it's keyboard-driven dude!");
    }
    CFRelease(element);
}

static Node *find_resize_sync_target(Daemon *d, AXUIElementRef element,
                                     int *desktop_index)
{
    if (d == NULL || element == NULL) {
        return NULL;
    }
    int index = -1;
    Node *node = find_node_by_ax_element(d, element, &index);
    if (node == NULL || index != d->active_desktop) {
        return NULL;
    }
    if (node->floating || node->hidden) {
        return NULL;
    }
    TrackedWindow *tracked = tracked_get(d, node->window_id);
    if (tracked == NULL || tracked->is_hidden) {
        return NULL;
    }
    if (count_tiling_leaves(d->desktops[index].tree.root) < 2) {
        return NULL;
    }
    if (desktop_index != NULL) {
        *desktop_index = index;
    }
    return node;
}

static void handle_window_resized(Daemon *daemon, AXUIElementRef element)
{
    if (daemon == NULL || element == NULL || daemon->shutting_down) {
        return;
    }
    if (CFAbsoluteTimeGetCurrent() < daemon->self_apply_guard_until) {
        return;
    }
    if (find_resize_sync_target(daemon, element, NULL) == NULL) {
        return;
    }
    if (daemon->pending_resize_ax != NULL) {
        CFRelease(daemon->pending_resize_ax);
    }
    daemon->pending_resize_ax = (AXUIElementRef)CFRetain(element);
    schedule_resize_sync_timer(
        daemon, CFAbsoluteTimeGetCurrent() + RESIZE_SYNC_DEBOUNCE_SEC);
}

static void resize_sync_timer_cb(CFRunLoopTimerRef timer, void *info)
{
    Daemon *d = (Daemon *)info;
    if (d == NULL) {
        return;
    }
    CFRunLoopTimerRef old_timer = d->resize_sync_timer;
    d->resize_sync_timer = NULL;
    if (old_timer != NULL) {
        CFRunLoopTimerInvalidate(old_timer);
        CFRelease(old_timer);
    }
    AXUIElementRef element = d->pending_resize_ax;
    d->pending_resize_ax = NULL;
    if (element == NULL) {
        return;
    }
    (void)timer;

    if (d->shutting_down) {
        CFRelease(element);
        return;
    }
    int desktop_index = -1;
    Node *node = find_resize_sync_target(d, element, &desktop_index);
    if (node == NULL) {
        CFRelease(element);
        return;
    }
    double ax_x = 0.0;
    double ax_y = 0.0;
    double ax_w = 0.0;
    double ax_h = 0.0;
    if (!ax_get_window_frame(element, &ax_x, &ax_y, &ax_w, &ax_h)) {
        CFRelease(element);
        return;
    }
    double dx = ax_w - node->rect.width;
    double dy = ax_h - node->rect.height;
    if (fabs(dx) <= 8.0 && fabs(dy) <= 8.0) {
        CFRelease(element);
        return;
    }

    Desktop *desktop = &d->desktops[desktop_index];
    bool master_layout = d->layout_mode == TREE_LAYOUT_MASTER_STACK;
    double prev_master_ratio = d->master_ratio;
    RatioSnapshot ratio_snapshot;
    ratio_snapshot.count = 0;
    if (!master_layout) {
        capture_ratio_snapshot(desktop->tree.root, &ratio_snapshot);
    }

    bool changed = false;
    Node *partner = NULL;
    double prev_target_weight = 0.0;
    double prev_partner_weight = 0.0;

    if (fabs(dx) > 8.0) {
        if (master_layout) {
            double usable_w = master_stack_usable_width(&desktop->tree);
            if (usable_w > 0.0) {
                Node *master = first_tiling_leaf(desktop->tree.root);
                double delta = (node == master ? dx : -dx) / usable_w;
                double new_ratio = d->master_ratio + delta;
                if (new_ratio < 0.25) {
                    new_ratio = 0.25;
                }
                if (new_ratio > 0.75) {
                    new_ratio = 0.75;
                }
                if (new_ratio != d->master_ratio) {
                    d->master_ratio = new_ratio;
                    changed = true;
                }
            }
        } else {
            bool moved_left = (ax_x - node->rect.x) > 4.0;
            const char *edge = moved_left ? "left" : "right";
            Node *ancestor = node->parent;
            while (ancestor != NULL &&
                   ancestor->split_type != SPLIT_HORIZONTAL) {
                ancestor = ancestor->parent;
            }
            Node *child = node;
            while (child != NULL && child->parent != ancestor) {
                child = child->parent;
            }
            bool in_first = ancestor != NULL && ancestor->first_child == child;
            const char *resize_edge = in_first ? "right" : "left";
            Node *resizing = NULL;
            double prev_ratio = 0.0;
            if (ancestor != NULL &&
                resize_focused_node(d, desktop, node, resize_edge, dx, 0.0,
                                    &resizing, &prev_ratio) &&
                resizing != NULL &&
                resizing->split_ratio != prev_ratio) {
                changed = true;
            }
            (void)edge;
        }
    }

    if (fabs(dy) > 8.0) {
        bool moved_top = (ax_y - node->rect.y) > 4.0;
        const char *edge = moved_top ? "top" : "bottom";
        double edge_dy = moved_top ? -dy : dy;
        if (master_layout) {
            size_t tiling_count =
                count_tiling_leaves(desktop->tree.root);
            size_t k = tiling_count > 1 ? tiling_count - 1 : 0;
            double usable_h =
                master_stack_usable_height(&desktop->tree, k);
            if (tree_resize_master_stack_vertical(
                    desktop->tree.root, node, edge, edge_dy, usable_h, 0.12,
                    &partner, &prev_target_weight, &prev_partner_weight)) {
                changed = true;
            }
        } else {
            FloatSnapshot float_snapshot;
            snapshot_init(&float_snapshot);
            capture_floating(&desktop->tree, &float_snapshot);
            Node *ancestor = NULL;
            double prev_ratio = 0.0;
            bool ok = tree_resize_bsp_vertical(
                &desktop->tree, node, edge, edge_dy, &ancestor, &prev_ratio);
            restore_floating(&desktop->tree, &float_snapshot);
            snapshot_free(&float_snapshot);
            if (ok && ancestor != NULL &&
                ancestor->split_ratio != prev_ratio) {
                changed = true;
            }
        }
    }

    if (!changed) {
        CFRelease(element);
        return;
    }

    apply_desktop_frames(d, d->active_desktop, true);
    if (active_desktop_has_min_size_overflow(d)) {
        if (master_layout) {
            d->master_ratio = prev_master_ratio;
            if (partner != NULL) {
                node->stack_weight = prev_target_weight;
                partner->stack_weight = prev_partner_weight;
            }
        } else {
            restore_ratio_snapshot(&ratio_snapshot);
        }
        apply_desktop_frames(d, d->active_desktop, true);
        d->last_warn_time = CFAbsoluteTimeGetCurrent();
        broadcast_warning(d, "Min size reached");
    } else {
        state_save(d);
    }
    CFRelease(element);
}

static bool move_focused_to_desktop(Daemon *daemon, int target_index)
{
    int source_index = daemon->active_desktop;
    if (target_index == source_index) {
        return true;
    }

    Desktop *source = &daemon->desktops[source_index];
    Node *node = desktop_focused_node(source);
    if (node == NULL) {
        return false;
    }

    uint32_t window_id = node->window_id;
    void *ax_ref = node->ax_ref;
    bool floating = node->floating;
    TreeRect floating_rect = node->rect;
    if (ax_ref == NULL) {
        return false;
    }

    node->ax_ref = NULL;
    FloatSnapshot snapshot;
    snapshot_init(&snapshot);
    capture_floating(&source->tree, &snapshot);
    (void)tree_remove(&source->tree, node);
    restore_floating(&source->tree, &snapshot);
    snapshot_free(&snapshot);

    if (source->fullscreen_window_id == window_id) {
        source->fullscreen_window_id = 0;
    }
    if (source->preselect_window_id == window_id) {
        source->has_preselect = false;
        source->preselect_window_id = 0;
    }
    if (source->last_focused_window_id == window_id) {
        source->last_focused_window_id = 0;
    }
    if (source->focused_window_id == window_id) {
        Node *next = NULL;
        if (source->last_focused_window_id != 0) {
            next = tree_find_window(&source->tree,
                                    source->last_focused_window_id);
        }
        if (next == NULL) {
            next = tree_biggest(&source->tree);
        }
        source->focused_window_id = next != NULL ? next->window_id : 0;
        if (source->focused_window_id == source->last_focused_window_id) {
            source->last_focused_window_id = 0;
        }
    }

    Desktop *target = &daemon->desktops[target_index];
    Node *insert_target = desktop_insert_target(target);
    Node *new_leaf = insert_window(daemon, target, insert_target, window_id,
                                   (AXUIElementRef)ax_ref, floating, &floating_rect);
    CFRelease((AXUIElementRef)ax_ref);
    if (new_leaf != NULL) {
        desktop_set_focus(target, window_id);
        move_node_hidden(daemon, new_leaf);
    }

    update_active_desktop(daemon);
    Node *focused = desktop_focused_node(source);
    if (focused != NULL && focused->ax_ref != NULL &&
        !ax_window_is_minimized((AXUIElementRef)focused->ax_ref)) {
        focus_window(daemon, (AXUIElementRef)focused->ax_ref);
    }
    daemon->ignore_layout_events_until = CFAbsoluteTimeGetCurrent() + LAYOUT_EVENT_COOLDOWN_SEC;
    broadcast_status(daemon);
    if (new_leaf != NULL) {
        state_save(daemon);
    }
    return new_leaf != NULL;
}

__attribute__((format(printf, 4, 5)))
static bool response_append(char *response, size_t response_size,
                            size_t *used, const char *fmt, ...)
{
    if (*used >= response_size) {
        return false;
    }
    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(response + *used, response_size - *used, fmt, args);
    va_end(args);
    if (written < 0) {
        response[*used] = '\0';
        return false;
    }
    if ((size_t)written >= response_size - *used) {
        response[response_size - 1] = '\0';
        *used = response_size - 1;
        return false;
    }
    *used += (size_t)written;
    return true;
}

static const char *rule_state_name(RuleState state)
{
    switch (state) {
    case RULE_STATE_TILED:
        return "tiled";
    case RULE_STATE_FLOATING:
        return "floating";
    case RULE_STATE_IGNORE:
        return "ignore";
    case RULE_STATE_NONE:
    default:
        return "none";
    }
}

static bool rule_attr_token(const char *token)
{
    return strncmp(token, "state=", 6) == 0 ||
           strncmp(token, "desktop=", 8) == 0 ||
           strncmp(token, "title=", 6) == 0;
}

static bool parse_rule_add(int argc, char *argv[], WindowRule *rule,
                           const char **error_message)
{
    memset(rule, 0, sizeof(*rule));
    rule->state = RULE_STATE_NONE;
    rule->desktop = -1;

    char target[128];
    size_t target_len = 0;
    target[0] = '\0';

    int i = 2;
    while (i < argc && !rule_attr_token(argv[i])) {
        size_t token_len = strlen(argv[i]);
        size_t separator = target_len > 0 ? 1 : 0;
        if (target_len + separator + token_len >= sizeof(target)) {
            *error_message = "err: rule target too long\n";
            return false;
        }
        if (separator != 0) {
            target[target_len++] = ' ';
        }
        memcpy(target + target_len, argv[i], token_len);
        target_len += token_len;
        target[target_len] = '\0';
        i++;
    }
    if (target_len == 0) {
        *error_message = "err: missing rule target\n";
        return false;
    }
    snprintf(rule->target, sizeof(rule->target), "%s", target);

    for (; i < argc; i++) {
        if (strncmp(argv[i], "state=", 6) == 0) {
            const char *value = argv[i] + 6;
            if (strcmp(value, "floating") == 0) {
                rule->state = RULE_STATE_FLOATING;
            } else if (strcmp(value, "tiled") == 0) {
                rule->state = RULE_STATE_TILED;
            } else if (strcmp(value, "ignore") == 0) {
                rule->state = RULE_STATE_IGNORE;
            } else {
                *error_message = "err: invalid rule state\n";
                return false;
            }
        } else if (strncmp(argv[i], "desktop=", 8) == 0) {
            int desktop = -1;
            if (!parse_desktop_arg(argv[i] + 8, &desktop)) {
                *error_message = "err: invalid rule desktop\n";
                return false;
            }
            rule->desktop = desktop;
        } else if (strncmp(argv[i], "title=", 6) == 0) {
            const char *value = argv[i] + 6;
            if (strlen(value) >= sizeof(rule->title_substr)) {
                *error_message = "err: rule title too long\n";
                return false;
            }
            snprintf(rule->title_substr, sizeof(rule->title_substr), "%s", value);
        } else {
            *error_message = "err: invalid rule attribute\n";
            return false;
        }
    }
    return true;
}

static void mark_node_floating(Daemon *daemon, Node *node)
{
    if (node == NULL || node->floating) {
        return;
    }
    TrackedWindow *tracked = tracked_get(daemon, node->window_id);
    if (tracked != NULL) {
        if (!tracked->is_hidden) {
            double x = 0.0;
            double y = 0.0;
            double w = 0.0;
            double h = 0.0;
            if (node->ax_ref != NULL &&
                ax_get_window_frame((AXUIElementRef)node->ax_ref,
                                    &x, &y, &w, &h)) {
                tracked->saved_frame.x = x;
                tracked->saved_frame.y = y;
                tracked->saved_frame.width = w;
                tracked->saved_frame.height = h;
                tracked->has_saved_frame = true;
            } else {
                tracked->saved_frame = node->rect;
                tracked->has_saved_frame = true;
            }
        } else if (!tracked->has_saved_frame) {
            tracked->saved_frame = node->rect;
            tracked->has_saved_frame = true;
        }
    }
    node->floating = true;
}

static void mark_node_tiled(Daemon *daemon, Node *node)
{
    if (node == NULL || !node->floating) {
        return;
    }
    node->floating = false;
    TrackedWindow *tracked = tracked_get(daemon, node->window_id);
    if (tracked != NULL) {
        tracked->has_saved_frame = false;
    }
}

static void enter_node_fullscreen(Daemon *daemon, Desktop *desktop, Node *node)
{
    if (daemon == NULL || desktop == NULL || node == NULL) {
        return;
    }
    if (desktop->fullscreen_window_id == node->window_id) {
        return;
    }
    if (node->floating) {
        TrackedWindow *tracked = tracked_get(daemon, node->window_id);
        if (tracked != NULL && !tracked->is_hidden) {
            double x = 0.0, y = 0.0, w = 0.0, h = 0.0;
            if (node->ax_ref != NULL &&
                ax_get_window_frame((AXUIElementRef)node->ax_ref,
                                    &x, &y, &w, &h)) {
                tracked->saved_frame = (TreeRect){x, y, w, h};
                tracked->has_saved_frame = true;
            } else if (!tracked->has_saved_frame) {
                tracked->saved_frame = node->rect;
                tracked->has_saved_frame = true;
            }
        }
    }
    desktop->fullscreen_window_id = node->window_id;
}

static void exit_desktop_fullscreen(Daemon *daemon, Desktop *desktop)
{
    if (daemon == NULL || desktop == NULL ||
        desktop->fullscreen_window_id == 0) {
        return;
    }
    uint32_t fs_id = desktop->fullscreen_window_id;
    desktop->fullscreen_window_id = 0;
    Node *fs_node = tree_find_window(&desktop->tree, fs_id);
    if (fs_node != NULL && fs_node->floating && fs_node->ax_ref != NULL) {
        TrackedWindow *tracked = tracked_get(daemon, fs_id);
        if (tracked != NULL && tracked->has_saved_frame &&
            !tracked->is_hidden &&
            !ax_window_is_minimized((AXUIElementRef)fs_node->ax_ref)) {
            TreeRect r = tracked->saved_frame;
            bool previous = daemon->is_applying_layout;
            daemon->is_applying_layout = true;
            (void)ax_move_resize((AXUIElementRef)fs_node->ax_ref,
                                 CGRectMake(r.x, r.y, r.width, r.height));
            daemon->is_applying_layout = previous;
            fs_node->rect = r;
        }
    }
}

static bool move_existing_node_to_desktop(Daemon *daemon, int source_index,
                                          Node *node, int target_index)
{
    if (node == NULL || !node_is_leaf(node) ||
        source_index < 0 || source_index >= DESKTOP_COUNT ||
        target_index < 0 || target_index >= DESKTOP_COUNT ||
        source_index == target_index) {
        return false;
    }

    Desktop *source = &daemon->desktops[source_index];
    Desktop *target = &daemon->desktops[target_index];
    uint32_t window_id = node->window_id;
    void *ax_ref = node->ax_ref;
    if (ax_ref == NULL) {
        return false;
    }
    bool floating = node->floating;
    TreeRect rect = node->rect;
    TrackedWindow *tracked = tracked_get(daemon, window_id);
    if (floating && tracked != NULL && tracked->is_hidden &&
        tracked->has_saved_frame) {
        rect = tracked->saved_frame;
    }

    node->ax_ref = NULL;
    FloatSnapshot snapshot;
    snapshot_init(&snapshot);
    capture_floating(&source->tree, &snapshot);
    (void)tree_remove(&source->tree, node);
    restore_floating(&source->tree, &snapshot);
    snapshot_free(&snapshot);

    if (source->fullscreen_window_id == window_id) {
        source->fullscreen_window_id = 0;
    }
    if (source->preselect_window_id == window_id) {
        source->has_preselect = false;
        source->preselect_window_id = 0;
    }
    if (source->last_focused_window_id == window_id) {
        source->last_focused_window_id = 0;
    }
    if (source->focused_window_id == window_id) {
        Node *next = NULL;
        if (source->last_focused_window_id != 0) {
            next = tree_find_window(&source->tree,
                                    source->last_focused_window_id);
        }
        if (next == NULL) {
            next = tree_biggest(&source->tree);
        }
        source->focused_window_id = next != NULL ? next->window_id : 0;
        if (source->focused_window_id == source->last_focused_window_id) {
            source->last_focused_window_id = 0;
        }
    }

    bool target_has_focus = target->focused_window_id != 0 &&
                            tree_find_window(&target->tree,
                                             target->focused_window_id) != NULL;
    Node *insert_target = desktop_insert_target(target);
    Node *new_leaf = insert_window(daemon, target, insert_target, window_id,
                                   (AXUIElementRef)ax_ref, floating,
                                   floating ? &rect : NULL);
    CFRelease((AXUIElementRef)ax_ref);
    if (new_leaf == NULL) {
        return false;
    }
    if (!target_has_focus) {
        desktop_set_focus(target, window_id);
    }
    if (target_index != daemon->active_desktop) {
        move_node_hidden(daemon, new_leaf);
    }
    return true;
}

static Node *visible_candidate_walk(Daemon *daemon, Node *node,
                                    bool require_different_pid)
{
    if (node == NULL) {
        return NULL;
    }
    if (!node_is_leaf(node)) {
        Node *found = visible_candidate_walk(daemon, node->first_child,
                                             require_different_pid);
        if (found != NULL) {
            return found;
        }
        return visible_candidate_walk(daemon, node->second_child,
                                      require_different_pid);
    }
    if (!node_is_visible_window(daemon, node)) {
        return NULL;
    }
    if (require_different_pid && daemon->last_destroy_pid > 0 &&
        node_pid(daemon, node) == daemon->last_destroy_pid) {
        return NULL;
    }
    return node;
}

static void ensure_active_focus_after_change(Daemon *daemon,
                                             uint32_t previous_focus_id)
{
    (void)previous_focus_id;
    if (daemon == NULL) {
        return;
    }
    Desktop *desktop = &daemon->desktops[daemon->active_desktop];
    Node *focused = NULL;
    if (desktop->focused_window_id != 0) {
        focused = tree_find_window(&desktop->tree,
                                   desktop->focused_window_id);
    }

    Node *candidate = NULL;
    if (focused != NULL && node_is_visible_window(daemon, focused) &&
        (daemon->last_destroy_pid <= 0 ||
         node_pid(daemon, focused) != daemon->last_destroy_pid)) {
        candidate = focused;
    }
    if (candidate == NULL) {
        candidate = visible_candidate_walk(daemon, desktop->tree.root, true);
    }
    if (candidate == NULL && focused != NULL &&
        node_is_visible_window(daemon, focused)) {
        candidate = focused;
    }
    if (candidate == NULL) {
        candidate = visible_candidate_walk(daemon, desktop->tree.root,
                                           false);
    }
    if (candidate == NULL || candidate->ax_ref == NULL) {
        return;
    }
    desktop_set_focus(desktop, candidate->window_id);
    focus_window(daemon, (AXUIElementRef)candidate->ax_ref);
}

static bool apply_rule_to_existing_windows(Daemon *daemon, const WindowRule *rule)
{
    WindowIdList all;
    all.items = NULL;
    all.count = 0;
    all.capacity = 0;
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        collect_leaf_ids_walk(daemon->desktops[i].tree.root, &all);
    }

    WindowIdList matching;
    matching.items = NULL;
    matching.count = 0;
    matching.capacity = 0;
    for (size_t i = 0; i < all.count; i++) {
        Node *node = find_node_anywhere(daemon, all.items[i], NULL);
        if (node != NULL && node_matches_rule(daemon, node, rule)) {
            id_list_push(&matching, all.items[i]);
        }
    }
    free(all.items);

    bool affected_active = false;
    if (rule->state == RULE_STATE_IGNORE) {
        for (size_t i = 0; i < matching.count; i++) {
            uint32_t window_id = matching.items[i];
            int desktop_index = -1;
            Node *node = find_node_anywhere(daemon, window_id, &desktop_index);
            if (node == NULL || desktop_index < 0) {
                continue;
            }
            if (desktop_index == daemon->active_desktop) {
                affected_active = true;
            }
            ignored_cache_add(daemon, window_id);
            remove_window_node(daemon, desktop_index, node);
        }
        free(matching.items);
        return affected_active;
    }

    for (size_t i = 0; i < matching.count; i++) {
        int desktop_index = -1;
        Node *node = find_node_anywhere(daemon, matching.items[i], &desktop_index);
        if (node == NULL || desktop_index < 0) {
            continue;
        }
        bool node_changed = false;
        if (rule->state == RULE_STATE_FLOATING && !node->floating) {
            mark_node_floating(daemon, node);
            node_changed = true;
        } else if (rule->state == RULE_STATE_TILED && node->floating) {
            mark_node_tiled(daemon, node);
            node_changed = true;
        }

        if (rule->desktop >= 0 && rule->desktop != desktop_index &&
            rule->desktop < DESKTOP_COUNT) {
            bool source_active = desktop_index == daemon->active_desktop;
            bool target_active = rule->desktop == daemon->active_desktop;
            if (move_existing_node_to_desktop(daemon, desktop_index, node,
                                              rule->desktop)) {
                if (source_active || target_active) {
                    affected_active = true;
                }
            }
        } else if (node_changed && desktop_index == daemon->active_desktop) {
            affected_active = true;
        }
    }
    free(matching.items);
    return affected_active;
}

static bool reapply_rules_to_existing_windows(Daemon *daemon)
{
    WindowIdList all;
    all.items = NULL;
    all.count = 0;
    all.capacity = 0;
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        collect_leaf_ids_walk(daemon->desktops[i].tree.root, &all);
    }

    bool affected_active = false;
    for (size_t i = 0; i < all.count; i++) {
        uint32_t window_id = all.items[i];
        int desktop_index = -1;
        Node *node = find_node_anywhere(daemon, window_id, &desktop_index);
        if (node == NULL || desktop_index < 0 || node->ax_ref == NULL) {
            continue;
        }
        pid_t pid = 0;
        if (!tracked_get_pid(daemon, window_id, &pid)) {
            if (AXUIElementGetPid((AXUIElementRef)node->ax_ref, &pid) != kAXErrorSuccess) {
                continue;
            }
        }
        RuleState state = RULE_STATE_NONE;
        int target_desktop = -1;
        resolve_window_rule(daemon, pid, (AXUIElementRef)node->ax_ref,
                            &state, &target_desktop);

        if (state == RULE_STATE_IGNORE) {
            if (desktop_index == daemon->active_desktop) {
                affected_active = true;
            }
            ignored_cache_add(daemon, window_id);
            remove_window_node(daemon, desktop_index, node);
            continue;
        }

        if (state == RULE_STATE_NONE) {
            AxWindowKind kind =
                ax_classify_window((AXUIElementRef)node->ax_ref);
            if (kind == AX_WIN_DIALOG_OR_POPUP) {
                if (desktop_index == daemon->active_desktop) {
                    affected_active = true;
                }
                ignored_cache_add(daemon, window_id);
                remove_window_node(daemon, desktop_index, node);
                continue;
            }
            if (kind == AX_WIN_NON_RESIZABLE) {
                state = RULE_STATE_FLOATING;
            } else if (kind == AX_WIN_STANDARD) {
                state = RULE_STATE_TILED;
            }
        }

        bool node_changed = false;
        if (state == RULE_STATE_FLOATING) {
            if (!node->floating) {
                mark_node_floating(daemon, node);
                node_changed = true;
            }
        } else if (state == RULE_STATE_TILED && node->floating) {
            mark_node_tiled(daemon, node);
            node_changed = true;
        }

        if (target_desktop >= 0 && target_desktop < DESKTOP_COUNT &&
            target_desktop != desktop_index) {
            bool source_active = desktop_index == daemon->active_desktop;
            bool target_active = target_desktop == daemon->active_desktop;
            if (move_existing_node_to_desktop(daemon, desktop_index, node,
                                              target_desktop)) {
                if (source_active || target_active) {
                    affected_active = true;
                }
            }
        } else if (node_changed && desktop_index == daemon->active_desktop) {
            affected_active = true;
        }
    }
    free(all.items);
    return affected_active;
}

static bool parse_scratchpad_slot(const char *arg, int *out_slot)
{
    if (arg == NULL || out_slot == NULL || arg[0] == '\0' || arg[1] != '\0') {
        return false;
    }
    if (arg[0] < '1' || arg[0] > '9') {
        return false;
    }
    *out_slot = arg[0] - '1';
    return true;
}

static int scratchpad_find_by_window_id(const Daemon *daemon, uint32_t window_id)
{
    if (daemon == NULL || window_id == 0) {
        return -1;
    }
    for (int i = 0; i < SCRATCHPAD_SLOTS; i++) {
        if (daemon->scratchpads[i].window_id == window_id) {
            return i;
        }
    }
    return -1;
}

static int scratchpad_find_by_ax(const Daemon *daemon, AXUIElementRef element)
{
    if (daemon == NULL || element == NULL) {
        return -1;
    }
    for (int i = 0; i < SCRATCHPAD_SLOTS; i++) {
        if (daemon->scratchpads[i].ax_ref != NULL &&
            CFEqual(daemon->scratchpads[i].ax_ref, element)) {
            return i;
        }
    }
    return -1;
}

static void scratchpad_clear_slot(Daemon *daemon, int slot)
{
    if (daemon == NULL || slot < 0 || slot >= SCRATCHPAD_SLOTS) {
        return;
    }
    ScratchpadSlot *sp = &daemon->scratchpads[slot];
    uint32_t window_id = sp->window_id;
    if (sp->ax_ref != NULL) {
        CFRelease(sp->ax_ref);
        sp->ax_ref = NULL;
    }
    sp->window_id = 0;
    sp->pid = 0;
    sp->visible = false;
    sp->has_frame = false;
    sp->frame = (TreeRect){0.0, 0.0, 0.0, 0.0};
    if (window_id != 0 &&
        find_node_anywhere(daemon, window_id, NULL) == NULL) {
        tracked_remove(daemon, window_id);
    }
}

static TreeRect scratchpad_compute_frame(Daemon *daemon, const ScratchpadSlot *sp)
{
    TreeRect bounds = daemon->screen_rect;
    double pad = daemon->desktops[daemon->active_desktop].tree.top_padding;
    if (pad < 0.0) {
        pad = 0.0;
    }
    double usable_x = bounds.x;
    double usable_y = bounds.y + pad;
    double usable_w = bounds.width > 0.0 ? bounds.width : 1280.0;
    double usable_h = bounds.height > pad ? bounds.height - pad : 720.0;

    TreeRect r;
    if (sp != NULL && sp->has_frame &&
        sp->frame.width >= 200.0 && sp->frame.height >= 150.0) {
        r = sp->frame;
        if (r.width > usable_w) {
            r.width = usable_w;
        }
        if (r.height > usable_h) {
            r.height = usable_h;
        }
        if (r.x < usable_x || r.x + r.width > usable_x + usable_w ||
            r.y < usable_y || r.y + r.height > usable_y + usable_h) {
            r.x = usable_x + (usable_w - r.width) * 0.5;
            r.y = usable_y + (usable_h - r.height) * 0.5;
        }
        return r;
    }

    r.width = usable_w * 0.70;
    r.height = usable_h * 0.70;
    if (r.width < 320.0) {
        r.width = usable_w;
    }
    if (r.height < 240.0) {
        r.height = usable_h;
    }
    r.x = usable_x + (usable_w - r.width) * 0.5;
    r.y = usable_y + (usable_h - r.height) * 0.5;
    return r;
}

static bool scratchpad_park_slot(Daemon *daemon, int slot)
{
    if (daemon == NULL || slot < 0 || slot >= SCRATCHPAD_SLOTS) {
        return false;
    }
    ScratchpadSlot *sp = &daemon->scratchpads[slot];
    if (sp->window_id == 0 || sp->ax_ref == NULL) {
        return false;
    }
    if (sp->visible) {
        double x = 0.0, y = 0.0, w = 0.0, h = 0.0;
        if (ax_get_window_frame(sp->ax_ref, &x, &y, &w, &h) &&
            !ax_is_point_in_park_zone(&daemon->park_cfg, x, y, 8.0) &&
            w >= 200.0 && h >= 150.0) {
            sp->frame = (TreeRect){x, y, w, h};
            sp->has_frame = true;
        }
    }

    double win_w = sp->has_frame ? sp->frame.width : 0.0;
    double px = 0.0;
    double py = 0.0;
    (void)ax_get_park_point(&daemon->park_cfg, win_w, &px, &py);

    bool ok = true;
    if (!ax_window_is_minimized(sp->ax_ref)) {
        bool previous = daemon->is_applying_layout;
        daemon->is_applying_layout = true;
        ok = ax_move_only(sp->ax_ref, px, py);
        daemon->is_applying_layout = previous;
    }
    sp->visible = false;
    TrackedWindow *tracked = tracked_get(daemon, sp->window_id);
    if (tracked != NULL) {
        tracked->is_hidden = ok;
    }
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    daemon->ignore_layout_events_until = now + LAYOUT_EVENT_COOLDOWN_SEC;
    daemon->self_apply_guard_until = now + SELF_APPLY_GUARD_SEC;
    return ok;
}

static bool scratchpad_show_slot(Daemon *daemon, int slot)
{
    if (daemon == NULL || slot < 0 || slot >= SCRATCHPAD_SLOTS) {
        return false;
    }
    ScratchpadSlot *sp = &daemon->scratchpads[slot];
    if (sp->window_id == 0 || sp->ax_ref == NULL) {
        return false;
    }
    if (!ax_is_window_valid(sp->ax_ref)) {
        scratchpad_clear_slot(daemon, slot);
        return false;
    }
    TreeRect r = scratchpad_compute_frame(daemon, sp);
    bool previous = daemon->is_applying_layout;
    daemon->is_applying_layout = true;
    bool ok = ax_move_resize(sp->ax_ref, CGRectMake(r.x, r.y, r.width, r.height));
    daemon->is_applying_layout = previous;
    if (!ok) {
        return false;
    }
    sp->frame = r;
    sp->has_frame = true;
    sp->visible = true;
    TrackedWindow *tracked = tracked_get(daemon, sp->window_id);
    if (tracked != NULL) {
        tracked->is_hidden = false;
    }
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    daemon->ignore_layout_events_until = now + LAYOUT_EVENT_COOLDOWN_SEC;
    daemon->self_apply_guard_until = now + SELF_APPLY_GUARD_SEC;
    focus_window(daemon, sp->ax_ref);
    return true;
}

static bool scratchpad_unmark_slot(Daemon *daemon, int slot)
{
    if (daemon == NULL || slot < 0 || slot >= SCRATCHPAD_SLOTS) {
        return false;
    }
    ScratchpadSlot *sp = &daemon->scratchpads[slot];
    if (sp->window_id == 0 || sp->ax_ref == NULL) {
        return false;
    }
    uint32_t window_id = sp->window_id;
    AXUIElementRef ax_ref = sp->ax_ref;
    sp->ax_ref = NULL;
    sp->window_id = 0;
    sp->pid = 0;
    sp->visible = false;
    sp->has_frame = false;
    sp->frame = (TreeRect){0.0, 0.0, 0.0, 0.0};

    Desktop *desktop = &daemon->desktops[daemon->active_desktop];
    Node *insert_target = desktop_insert_target(desktop);
    Node *leaf = insert_window(daemon, desktop, insert_target, window_id,
                               ax_ref, false, NULL);
    CFRelease(ax_ref);
    if (leaf == NULL) {
        return false;
    }
    TrackedWindow *tracked = tracked_get(daemon, window_id);
    if (tracked != NULL) {
        tracked->is_hidden = false;
        tracked->has_saved_frame = false;
    }
    desktop_set_focus(desktop, window_id);
    update_active_desktop(daemon);
    if (leaf->ax_ref != NULL) {
        focus_window(daemon, (AXUIElementRef)leaf->ax_ref);
    }
    broadcast_status(daemon);
    state_save(daemon);
    return true;
}

static bool scratchpad_mark_focused(Daemon *daemon, int slot)
{
    if (daemon == NULL || slot < 0 || slot >= SCRATCHPAD_SLOTS) {
        return false;
    }
    Desktop *desktop = &daemon->desktops[daemon->active_desktop];
    Node *focused = desktop_focused_node(desktop);
    if (focused == NULL || focused->ax_ref == NULL) {
        return false;
    }

    uint32_t window_id = focused->window_id;
    AXUIElementRef ax_ref = (AXUIElementRef)focused->ax_ref;
    pid_t pid = 0;
    if (!tracked_get_pid(daemon, window_id, &pid)) {
        if (AXUIElementGetPid(ax_ref, &pid) != kAXErrorSuccess) {
            pid = 0;
        }
    }

    if (daemon->scratchpads[slot].window_id != 0) {
        (void)scratchpad_unmark_slot(daemon, slot);
        focused = tree_find_window(&desktop->tree, window_id);
        if (focused == NULL || focused->ax_ref == NULL) {
            return false;
        }
        ax_ref = (AXUIElementRef)focused->ax_ref;
    }

    TreeRect saved = {0.0, 0.0, 0.0, 0.0};
    bool has_saved = false;
    double x = 0.0, y = 0.0, w = 0.0, h = 0.0;
    if (ax_get_window_frame(ax_ref, &x, &y, &w, &h) &&
        !ax_is_point_in_park_zone(&daemon->park_cfg, x, y, 8.0) &&
        w >= 200.0 && h >= 150.0) {
        saved = (TreeRect){x, y, w, h};
        has_saved = true;
    }

    focused->ax_ref = NULL;
    FloatSnapshot snapshot;
    snapshot_init(&snapshot);
    capture_floating(&desktop->tree, &snapshot);
    (void)tree_remove(&desktop->tree, focused);
    restore_floating(&desktop->tree, &snapshot);
    snapshot_free(&snapshot);

    if (desktop->fullscreen_window_id == window_id) {
        desktop->fullscreen_window_id = 0;
    }
    if (desktop->preselect_window_id == window_id) {
        desktop->has_preselect = false;
        desktop->preselect_window_id = 0;
    }
    if (desktop->last_focused_window_id == window_id) {
        desktop->last_focused_window_id = 0;
    }
    if (desktop->focused_window_id == window_id) {
        Node *next = NULL;
        if (desktop->last_focused_window_id != 0) {
            next = tree_find_window(&desktop->tree,
                                    desktop->last_focused_window_id);
        }
        if (next == NULL) {
            next = tree_biggest(&desktop->tree);
        }
        desktop->focused_window_id = next != NULL ? next->window_id : 0;
        if (desktop->focused_window_id == desktop->last_focused_window_id) {
            desktop->last_focused_window_id = 0;
        }
    }

    ScratchpadSlot *sp = &daemon->scratchpads[slot];
    sp->window_id = window_id;
    sp->pid = pid;
    sp->ax_ref = ax_ref;
    sp->visible = false;
    sp->has_frame = has_saved;
    sp->frame = saved;

    (void)scratchpad_park_slot(daemon, slot);
    update_active_desktop(daemon);
    Node *next_focus = desktop_focused_node(desktop);
    if (next_focus != NULL && next_focus->ax_ref != NULL &&
        !ax_window_is_minimized((AXUIElementRef)next_focus->ax_ref)) {
        focus_window(daemon, (AXUIElementRef)next_focus->ax_ref);
    }
    broadcast_status(daemon);
    state_save(daemon);
    return true;
}

static void scratchpad_on_display_reconfig(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    for (int s = 0; s < SCRATCHPAD_SLOTS; s++) {
        ScratchpadSlot *sp = &daemon->scratchpads[s];
        if (sp->window_id == 0 || sp->ax_ref == NULL) {
            continue;
        }
        if (sp->visible) {
            TreeRect r = scratchpad_compute_frame(daemon, sp);
            bool previous = daemon->is_applying_layout;
            daemon->is_applying_layout = true;
            if (ax_move_resize(sp->ax_ref,
                               CGRectMake(r.x, r.y, r.width, r.height))) {
                sp->frame = r;
                sp->has_frame = true;
            }
            daemon->is_applying_layout = previous;
        } else {
            (void)scratchpad_park_slot(daemon, s);
        }
    }
}

static void scratchpad_restore_all_visible(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    for (int s = 0; s < SCRATCHPAD_SLOTS; s++) {
        ScratchpadSlot *sp = &daemon->scratchpads[s];
        if (sp->window_id == 0 || sp->ax_ref == NULL || sp->visible) {
            continue;
        }
        if (ax_window_is_minimized(sp->ax_ref)) {
            continue;
        }
        TreeRect r = scratchpad_compute_frame(daemon, sp);
        (void)ax_move_resize(sp->ax_ref, CGRectMake(r.x, r.y, r.width, r.height));
        sp->visible = true;
        TrackedWindow *tracked = tracked_get(daemon, sp->window_id);
        if (tracked != NULL) {
            tracked->is_hidden = false;
        }
    }
}

static void handle_command(Daemon *daemon, char *line, char *response, size_t response_size)
{
    char *argv[32];
    int argc = tokenize_command(line, argv, 32);
    if (argc <= 0) {
        snprintf(response, response_size, "err: empty command\n");
        return;
    }

    if (strcmp(argv[0], "quit") == 0 && argc == 1) {
        snprintf(response, response_size, "ok\n");
        daemon->running = false;
        CFRunLoopStop(CFRunLoopGetMain());
        return;
    }

    if (strcmp(argv[0], "query") == 0 && argc == 2) {
        if (strcmp(argv[1], "-d") == 0) {
            snprintf(response, response_size, "%d\n", daemon->active_desktop + 1);
            return;
        }
        if (strcmp(argv[1], "-s") == 0) {
            format_status_line(daemon, response, response_size);
            return;
        }
        if (strcmp(argv[1], "-D") == 0) {
            size_t used = 0;
            response[0] = '\0';
            for (int i = 0; i < DESKTOP_COUNT; i++) {
                size_t windows = count_desktop_windows(daemon->desktops[i].tree.root);
                bool active = i == daemon->active_desktop;
                if (windows == 0 && !active) {
                    continue;
                }
                int written = snprintf(response + used, response_size - used,
                                       "%s%d%s", used > 0 ? " " : "",
                                       i + 1, active ? "*" : "");
                if (written < 0 || (size_t)written >= response_size - used) {
                    break;
                }
                used += (size_t)written;
            }
            if (used + 2 <= response_size) {
                response[used++] = '\n';
                response[used] = '\0';
            }
            return;
        }
        snprintf(response, response_size, "err: unknown query\n");
        return;
    }

    if (strcmp(argv[0], "rule") == 0) {
        if (argc < 2) {
            snprintf(response, response_size, "err: missing rule option\n");
            return;
        }
        if (strcmp(argv[1], "-l") == 0) {
            if (argc != 2) {
                snprintf(response, response_size, "err: invalid rule list\n");
                return;
            }
            size_t used = 0;
            response[0] = '\0';
            for (size_t i = 0; i < daemon->rule_count; i++) {
                const WindowRule *rule = &daemon->rules[i];
                if (!response_append(response, response_size, &used,
                                     "%s", rule->target)) {
                    break;
                }
                if (rule->title_substr[0] != '\0' &&
                    !response_append(response, response_size, &used,
                                     " title=%s", rule->title_substr)) {
                    break;
                }
                if (rule->state != RULE_STATE_NONE &&
                    !response_append(response, response_size, &used,
                                     " state=%s",
                                     rule_state_name(rule->state))) {
                    break;
                }
                if (rule->desktop >= 0 &&
                    !response_append(response, response_size, &used,
                                     " desktop=%d", rule->desktop + 1)) {
                    break;
                }
                if (!response_append(response, response_size, &used, "\n")) {
                    break;
                }
            }
            return;
        }
        if (strcmp(argv[1], "-r") == 0) {
            if (argc < 3) {
                snprintf(response, response_size, "err: missing rule target\n");
                return;
            }
            char target[128];
            size_t target_len = 0;
            target[0] = '\0';
            for (int i = 2; i < argc; i++) {
                size_t token_len = strlen(argv[i]);
                size_t separator = target_len > 0 ? 1 : 0;
                if (target_len + separator + token_len >= sizeof(target)) {
                    snprintf(response, response_size, "err: rule target too long\n");
                    return;
                }
                if (separator != 0) {
                    target[target_len++] = ' ';
                }
                memcpy(target + target_len, argv[i], token_len);
                target_len += token_len;
                target[target_len] = '\0';
            }
            flush_pending_desktop_switch(daemon);
            if (ascii_case_equal(target, "all")) {
                daemon->rule_count = 0;
            } else {
                size_t write_index = 0;
                for (size_t i = 0; i < daemon->rule_count; i++) {
                    if (ascii_case_equal(daemon->rules[i].target, target)) {
                        continue;
                    }
                    if (write_index != i) {
                        daemon->rules[write_index] = daemon->rules[i];
                    }
                    write_index++;
                }
                daemon->rule_count = write_index;
            }
            ignored_cache_clear(daemon);
            uint32_t old_focus_id =
                daemon->desktops[daemon->active_desktop].focused_window_id;
            bool affected_active = reapply_rules_to_existing_windows(daemon);
            (void)sync_windows(daemon, false);
            if (affected_active) {
                apply_desktop_frames(daemon, daemon->active_desktop, true);
                ensure_active_focus_after_change(daemon, old_focus_id);
            }
            broadcast_status(daemon);
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }
        if (strcmp(argv[1], "-a") == 0) {
            if (argc < 3) {
                snprintf(response, response_size, "err: missing rule target\n");
                return;
            }
            if (daemon->rule_count >= MAX_WINDOW_RULES) {
                snprintf(response, response_size, "err: rule table full\n");
                return;
            }
            WindowRule rule;
            const char *error_message = NULL;
            if (!parse_rule_add(argc, argv, &rule, &error_message)) {
                snprintf(response, response_size, "%s",
                         error_message != NULL ? error_message
                                               : "err: invalid rule\n");
                return;
            }
            flush_pending_desktop_switch(daemon);
            daemon->rules[daemon->rule_count++] = rule;
            if (rule.state == RULE_STATE_TILED ||
                rule.state == RULE_STATE_FLOATING) {
                ignored_cache_clear(daemon);
            }
            uint32_t old_focus_id =
                daemon->desktops[daemon->active_desktop].focused_window_id;
            bool affected_active =
                apply_rule_to_existing_windows(daemon, &rule);
            (void)sync_windows(daemon, false);
            if (affected_active) {
                apply_desktop_frames(daemon, daemon->active_desktop, true);
                ensure_active_focus_after_change(daemon, old_focus_id);
            }
            broadcast_status(daemon);
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }
        snprintf(response, response_size, "err: invalid rule command\n");
        return;
    }

    if (strcmp(argv[0], "desktop") == 0 && argc == 3 &&
        strcmp(argv[1], "-f") == 0) {
        int target = -1;
        if (strcmp(argv[2], "last") == 0) {
            if (daemon->last_desktop < 0 ||
                daemon->last_desktop >= DESKTOP_COUNT) {
                snprintf(response, response_size, "err: no last desktop\n");
                return;
            }
            target = daemon->last_desktop;
        } else if (!parse_desktop_arg(argv[2], &target)) {
            snprintf(response, response_size, "err: invalid desktop\n");
            return;
        }
        cancel_focus_guard_timers(daemon);
        switch_desktop(daemon, target);
        snprintf(response, response_size, "ok\n");
        return;
    }

    if (strcmp(argv[0], "wm") == 0 && argc == 2 && strcmp(argv[1], "-r") == 0) {
        reconfigure_displays(daemon);
        snprintf(response, response_size, "ok\n");
        return;
    }

    if (strcmp(argv[0], "wm") == 0 && argc == 2 &&
        (strcmp(argv[1], "--reload") == 0 || strcmp(argv[1], "-R") == 0)) {
        if (!bspmrc_is_executable()) {
            snprintf(response, response_size,
                     "err: ~/.config/bspm/bspmrc not found or not executable\n");
            return;
        }
        flush_pending_desktop_switch(daemon);
        daemon->rule_count = 0;
        load_default_rules(daemon);
        ignored_cache_clear(daemon);
        schedule_bspmrc_launch(daemon);
        broadcast_warning(daemon, "Config reloaded");
        snprintf(response, response_size, "ok\n");
        return;
    }

    if (strcmp(argv[0], "config") == 0 && argc >= 2) {
        if (strcmp(argv[1], "park_corner") == 0) {
            if (argc == 2) {
                snprintf(response, response_size, "%s\n",
                         park_corner_name(daemon->park_cfg.corner));
                return;
            }
            if (argc != 3) {
                snprintf(response, response_size, "err: invalid park corner\n");
                return;
            }
            AxParkCorner corner;
            if (!parse_park_corner_arg(argv[2], &corner)) {
                snprintf(response, response_size, "err: invalid park corner\n");
                return;
            }
            if (corner != daemon->park_cfg.corner) {
                flush_pending_desktop_switch(daemon);
                daemon->park_cfg.corner = corner;
                repark_hidden_windows(daemon);
            }
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }
        if (strcmp(argv[1], "park_display") == 0) {
            if (argc == 2) {
                snprintf(response, response_size, "%d\n",
                         daemon->park_cfg.display_index);
                return;
            }
            if (argc != 3) {
                snprintf(response, response_size, "err: invalid park display\n");
                return;
            }
            int display = 0;
            if (!parse_park_display_arg(argv[2], &display)) {
                snprintf(response, response_size, "err: invalid park display\n");
                return;
            }
            if (display != daemon->park_cfg.display_index) {
                flush_pending_desktop_switch(daemon);
                daemon->park_cfg.display_index = display;
                repark_hidden_windows(daemon);
            }
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }
        if (strcmp(argv[1], "focus_follows_mouse") == 0) {
            if (argc == 2) {
                snprintf(response, response_size, "%s\n",
                         daemon->focus_follows_mouse ? "on" : "off");
                return;
            }
            if (argc != 3) {
                snprintf(response, response_size, "err: invalid value\n");
                return;
            }
            bool next_val = daemon->focus_follows_mouse;
            if (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "true") == 0 ||
                strcmp(argv[2], "1") == 0) {
                next_val = true;
            } else if (strcmp(argv[2], "off") == 0 ||
                       strcmp(argv[2], "false") == 0 ||
                       strcmp(argv[2], "0") == 0) {
                next_val = false;
            } else if (strcmp(argv[2], "toggle") == 0) {
                next_val = !daemon->focus_follows_mouse;
            } else {
                snprintf(response, response_size,
                         "err: expected on|off|toggle\n");
                return;
            }
            daemon->focus_follows_mouse = next_val;
            sync_ffm_timer(daemon);
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }
        if (strcmp(argv[1], "top_padding") == 0) {
            if (argc == 2) {
                snprintf(response, response_size, "%.1f\n",
                         effective_top_padding(daemon));
                return;
            }
            if (argc != 3) {
                snprintf(response, response_size, "err: invalid value\n");
                return;
            }
            double pad = 0.0;
            if (!parse_double_arg(argv[2], &pad) || pad < 0.0) {
                snprintf(response, response_size, "err: negative padding\n");
                return;
            }
            flush_pending_desktop_switch(daemon);
            daemon->top_padding_default = pad;
            apply_effective_top_padding(daemon);
            update_active_desktop(daemon);
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }
        if (strcmp(argv[1], "top_padding_builtin") == 0 ||
            strcmp(argv[1], "top_padding_external") == 0) {
            bool is_builtin_key = strcmp(argv[1], "top_padding_builtin") == 0;
            if (argc == 2) {
                bool has_val = is_builtin_key
                                   ? daemon->has_top_padding_builtin
                                   : daemon->has_top_padding_external;
                double val = is_builtin_key ? daemon->top_padding_builtin
                                            : daemon->top_padding_external;
                if (has_val) {
                    snprintf(response, response_size, "%.1f\n", val);
                } else {
                    snprintf(response, response_size, "default (%.1f)\n",
                             daemon->top_padding_default);
                }
                return;
            }
            if (argc != 3) {
                snprintf(response, response_size, "err: invalid value\n");
                return;
            }
            flush_pending_desktop_switch(daemon);
            if (strcmp(argv[2], "default") == 0 ||
                strcmp(argv[2], "reset") == 0) {
                if (is_builtin_key) {
                    daemon->has_top_padding_builtin = false;
                } else {
                    daemon->has_top_padding_external = false;
                }
            } else {
                double pad = 0.0;
                if (!parse_double_arg(argv[2], &pad) || pad < 0.0) {
                    snprintf(response, response_size, "err: negative padding\n");
                    return;
                }
                if (is_builtin_key) {
                    daemon->top_padding_builtin = pad;
                    daemon->has_top_padding_builtin = true;
                } else {
                    daemon->top_padding_external = pad;
                    daemon->has_top_padding_external = true;
                }
            }
            apply_effective_top_padding(daemon);
            update_active_desktop(daemon);
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }
        if (argc != 3) {
            snprintf(response, response_size, "err: invalid config\n");
            return;
        }
        if (strcmp(argv[1], "layout") == 0) {
            if (strcmp(argv[2], "master") == 0) {
                daemon->layout_mode = TREE_LAYOUT_MASTER_STACK;
            } else if (strcmp(argv[2], "bsp") == 0) {
                daemon->layout_mode = TREE_LAYOUT_BSP;
            } else {
                snprintf(response, response_size, "err: invalid layout\n");
                return;
            }
            flush_pending_desktop_switch(daemon);
            update_active_desktop(daemon);
            broadcast_status(daemon);
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }

        double value = 0.0;
        if (!parse_double_arg(argv[2], &value)) {
            snprintf(response, response_size, "err: invalid value\n");
            return;
        }
        double prev_master_ratio = daemon->master_ratio;
        bool master_ratio_changed = false;
        if (strcmp(argv[1], "window_gap") == 0) {
            if (value < 0.0) {
                snprintf(response, response_size, "err: negative gap\n");
                return;
            }
            for (int i = 0; i < DESKTOP_COUNT; i++) {
                daemon->desktops[i].tree.window_gap = value;
            }
        } else if (strcmp(argv[1], "split_ratio") == 0) {
            if (value <= 0.0) {
                snprintf(response, response_size, "err: invalid ratio\n");
                return;
            }
            if (value < TREE_MIN_RATIO) {
                value = TREE_MIN_RATIO;
            }
            if (value > TREE_MAX_RATIO) {
                value = TREE_MAX_RATIO;
            }
            daemon->config_split_ratio = value;
        } else if (strcmp(argv[1], "master_ratio") == 0) {
            if (value < 0.25) {
                value = 0.25;
            }
            if (value > 0.75) {
                value = 0.75;
            }
            flush_pending_desktop_switch(daemon);
            daemon->master_ratio = value;
            master_ratio_changed = true;
        } else {
            snprintf(response, response_size, "err: unknown config key\n");
            return;
        }
        if (master_ratio_changed) {
            apply_desktop_frames(daemon, daemon->active_desktop, true);
            if (daemon->layout_mode == TREE_LAYOUT_MASTER_STACK &&
                active_desktop_has_min_size_overflow(daemon)) {
                daemon->master_ratio = prev_master_ratio;
                apply_desktop_frames(daemon, daemon->active_desktop, true);
                daemon->last_warn_time = CFAbsoluteTimeGetCurrent();
                broadcast_warning(daemon, "Min size reached");
                snprintf(response, response_size, "warn: min size reached\n");
                return;
            }
            broadcast_status(daemon);
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }
        update_active_desktop(daemon);
        snprintf(response, response_size, "ok\n");
        return;
    }

    if (strcmp(argv[0], "scratchpad") == 0 && argc >= 2) {
        if (argc == 2 && strcmp(argv[1], "list") == 0) {
            size_t pos = 0;
            bool any = false;
            for (int s = 0; s < SCRATCHPAD_SLOTS; s++) {
                if (daemon->scratchpads[s].window_id == 0) {
                    continue;
                }
                any = true;
                int n = snprintf(response + pos, response_size - pos,
                                 "%d: %s (wid=%u)\n", s + 1,
                                 daemon->scratchpads[s].visible ? "visible"
                                                                : "hidden",
                                 daemon->scratchpads[s].window_id);
                if (n <= 0 || (size_t)n >= response_size - pos) {
                    break;
                }
                pos += (size_t)n;
            }
            if (!any) {
                snprintf(response, response_size, "none\n");
            }
            return;
        }

        int slot = 0;
        if (argc == 3 && !parse_scratchpad_slot(argv[2], &slot)) {
            snprintf(response, response_size, "err: invalid scratchpad slot (1..9)\n");
            return;
        }
        if (argc > 3) {
            snprintf(response, response_size, "err: invalid scratchpad command\n");
            return;
        }

        flush_pending_desktop_switch(daemon);

        if (strcmp(argv[1], "mark") == 0) {
            if (!scratchpad_mark_focused(daemon, slot)) {
                snprintf(response, response_size, "err: no focused window\n");
                return;
            }
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (strcmp(argv[1], "unmark") == 0) {
            if (!scratchpad_unmark_slot(daemon, slot)) {
                snprintf(response, response_size, "err: empty scratchpad slot\n");
                return;
            }
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (strcmp(argv[1], "toggle") == 0) {
            ScratchpadSlot *sp = &daemon->scratchpads[slot];
            if (sp->window_id == 0) {
                snprintf(response, response_size, "err: empty scratchpad slot\n");
                return;
            }
            if (sp->visible) {
                (void)scratchpad_park_slot(daemon, slot);
                Desktop *desktop = &daemon->desktops[daemon->active_desktop];
                Node *focused = desktop_focused_node(desktop);
                if (focused != NULL && focused->ax_ref != NULL &&
                    !ax_window_is_minimized((AXUIElementRef)focused->ax_ref)) {
                    focus_window(daemon, (AXUIElementRef)focused->ax_ref);
                }
            } else {
                if (!scratchpad_show_slot(daemon, slot)) {
                    snprintf(response, response_size, "err: scratchpad show failed\n");
                    return;
                }
            }
            snprintf(response, response_size, "ok\n");
            return;
        }

        snprintf(response, response_size, "err: invalid scratchpad command\n");
        return;
    }

    if (strcmp(argv[0], "node") == 0) {
        Desktop *desktop = &daemon->desktops[daemon->active_desktop];
        if (argc == 2 && strcmp(argv[1], "-c") == 0) {
            Node *focused = desktop_focused_node(desktop);
            if (focused == NULL || focused->ax_ref == NULL) {
                snprintf(response, response_size, "err: no focused window\n");
                return;
            }
            if (!ax_close((AXUIElementRef)focused->ax_ref)) {
                snprintf(response, response_size, "err: close failed\n");
                return;
            }
            (void)sync_windows(daemon, false);
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (argc == 3 && (strcmp(argv[1], "-f") == 0 || strcmp(argv[1], "-s") == 0)) {
            Node *focused = desktop_focused_node(desktop);
            if (focused == NULL) {
                snprintf(response, response_size, "err: no focused window\n");
                return;
            }
            Node *target = NULL;
            if (!resolve_target_node(daemon, desktop, focused, argv[2], &target)) {
                snprintf(response, response_size, "err: no neighbor\n");
                return;
            }
            if (strcmp(argv[1], "-f") == 0) {
                desktop_set_focus(desktop, target->window_id);
                if (target->ax_ref != NULL) {
                    focus_window(daemon, (AXUIElementRef)target->ax_ref);
                }
            } else if (target != focused) {
                if (focused->floating || target->floating) {
                    snprintf(response, response_size, "err: cannot swap floating\n");
                    return;
                }
                uint32_t focus_id = focused->window_id;
                FloatSnapshot snapshot;
                snapshot_init(&snapshot);
                capture_floating(&desktop->tree, &snapshot);
                bool swapped = tree_swap(&desktop->tree, focused, target);
                restore_floating(&desktop->tree, &snapshot);
                snapshot_free(&snapshot);
                if (!swapped) {
                    snprintf(response, response_size, "err: swap failed\n");
                    return;
                }
                desktop->focused_window_id = focus_id;
                update_active_desktop(daemon);
                state_save(daemon);
                Node *new_focus = tree_find_window(&desktop->tree, focus_id);
                if (new_focus != NULL && new_focus->ax_ref != NULL) {
                    focus_window(daemon, (AXUIElementRef)new_focus->ax_ref);
                }
            }
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (argc == 5 && strcmp(argv[1], "-z") == 0) {
            double dx = 0.0;
            double dy = 0.0;
            if (!parse_double_arg(argv[3], &dx) || !parse_double_arg(argv[4], &dy)) {
                snprintf(response, response_size, "err: invalid delta\n");
                return;
            }
            bool horizontal = strcmp(argv[2], "left") == 0 ||
                              strcmp(argv[2], "right") == 0;
            bool vertical = strcmp(argv[2], "top") == 0 ||
                            strcmp(argv[2], "bottom") == 0;
            if (!horizontal && !vertical) {
                snprintf(response, response_size, "err: cannot resize\n");
                return;
            }
            flush_pending_desktop_switch(daemon);

            if (vertical) {
                size_t tiling_count =
                    count_tiling_leaves(desktop->tree.root);
                if (tiling_count < 2 || dy == 0.0) {
                    snprintf(response, response_size, "ok\n");
                    return;
                }
                Node *target =
                    select_vertical_resize_target(daemon, desktop);
                if (target == NULL) {
                    snprintf(response, response_size, "ok\n");
                    return;
                }

                if (daemon->layout_mode == TREE_LAYOUT_MASTER_STACK) {
                    size_t k = tiling_count - 1;
                    double usable_h =
                        master_stack_usable_height(&desktop->tree, k);
                    Node *partner = NULL;
                    double prev_target_weight = 0.0;
                    double prev_partner_weight = 0.0;
                    if (!tree_resize_master_stack_vertical(
                            desktop->tree.root, target, argv[2], dy,
                            usable_h, 0.12, &partner, &prev_target_weight,
                            &prev_partner_weight)) {
                        snprintf(response, response_size, "ok\n");
                        return;
                    }
                    apply_desktop_frames(daemon, daemon->active_desktop,
                                         true);
                    if (active_desktop_has_min_size_overflow(daemon)) {
                        target->stack_weight = prev_target_weight;
                        if (partner != NULL) {
                            partner->stack_weight = prev_partner_weight;
                        }
                        apply_desktop_frames(daemon,
                                             daemon->active_desktop, true);
                        daemon->last_warn_time =
                            CFAbsoluteTimeGetCurrent();
                        broadcast_warning(daemon, "Min size reached");
                        snprintf(response, response_size,
                                 "warn: min size reached\n");
                        return;
                    }
                    state_save(daemon);
                    snprintf(response, response_size, "ok\n");
                    return;
                }

                RatioSnapshot ratio_snapshot;
                capture_ratio_snapshot(desktop->tree.root,
                                       &ratio_snapshot);
                FloatSnapshot float_snapshot;
                snapshot_init(&float_snapshot);
                capture_floating(&desktop->tree, &float_snapshot);
                Node *ancestor = NULL;
                double prev_ratio = 0.0;
                bool changed = tree_resize_bsp_vertical(
                    &desktop->tree, target, argv[2], dy, &ancestor,
                    &prev_ratio);
                restore_floating(&desktop->tree, &float_snapshot);
                snapshot_free(&float_snapshot);
                if (!changed || ancestor == NULL ||
                    ancestor->split_ratio == prev_ratio) {
                    snprintf(response, response_size, "ok\n");
                    return;
                }
                apply_desktop_frames(daemon, daemon->active_desktop,
                                     true);
                if (active_desktop_has_min_size_overflow(daemon)) {
                    restore_ratio_snapshot(&ratio_snapshot);
                    apply_desktop_frames(daemon, daemon->active_desktop,
                                         true);
                    daemon->last_warn_time =
                        CFAbsoluteTimeGetCurrent();
                    broadcast_warning(daemon, "Min size reached");
                    snprintf(response, response_size,
                             "warn: min size reached\n");
                    return;
                }
                state_save(daemon);
                snprintf(response, response_size, "ok\n");
                return;
            }

            if (daemon->layout_mode == TREE_LAYOUT_MASTER_STACK) {
                if (count_tiling_leaves(desktop->tree.root) < 2) {
                    snprintf(response, response_size, "ok\n");
                    return;
                }
                double usable_w =
                    master_stack_usable_width(&desktop->tree);
                if (!(usable_w > 0.0)) {
                    snprintf(response, response_size, "ok\n");
                    return;
                }
                double prev_ratio = daemon->master_ratio;
                double delta = dx / usable_w;
                double new_ratio = prev_ratio + delta;
                if (new_ratio < 0.25) {
                    new_ratio = 0.25;
                }
                if (new_ratio > 0.75) {
                    new_ratio = 0.75;
                }
                daemon->master_ratio = new_ratio;
                apply_desktop_frames(daemon, daemon->active_desktop, true);
                if (active_desktop_has_min_size_overflow(daemon)) {
                    daemon->master_ratio = prev_ratio;
                    apply_desktop_frames(daemon, daemon->active_desktop, true);
                    daemon->last_warn_time = CFAbsoluteTimeGetCurrent();
                    broadcast_warning(daemon, "Min size reached");
                    snprintf(response, response_size,
                             "warn: min size reached\n");
                    return;
                }
                state_save(daemon);
                snprintf(response, response_size, "ok\n");
                return;
            }

            Node *focused = desktop_focused_node(desktop);
            if (focused == NULL) {
                snprintf(response, response_size, "err: no focused window\n");
                return;
            }
            Node *resize_ancestor = NULL;
            double prev_split_ratio = 0.0;
            if (!resize_focused_node(daemon, desktop, focused, argv[2], dx, dy,
                                     &resize_ancestor, &prev_split_ratio)) {
                snprintf(response, response_size, "err: cannot resize\n");
                return;
            }
            apply_desktop_frames(daemon, daemon->active_desktop, true);
            if (active_desktop_has_min_size_overflow(daemon)) {
                if (resize_ancestor != NULL) {
                    resize_ancestor->split_ratio = prev_split_ratio;
                }
                apply_desktop_frames(daemon, daemon->active_desktop, true);
                daemon->last_warn_time = CFAbsoluteTimeGetCurrent();
                broadcast_warning(daemon, "Min size reached");
                snprintf(response, response_size, "warn: min size reached\n");
                return;
            }
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (argc == 3 && strcmp(argv[1], "-R") == 0) {
            int degrees = 0;
            if (strcmp(argv[2], "90") == 0) {
                degrees = 90;
            } else if (strcmp(argv[2], "180") == 0) {
                degrees = 180;
            } else if (strcmp(argv[2], "270") == 0) {
                degrees = 270;
            } else {
                snprintf(response, response_size, "err: invalid angle\n");
                return;
            }
            FloatSnapshot snapshot;
            snapshot_init(&snapshot);
            capture_floating(&desktop->tree, &snapshot);
            bool ok = tree_rotate(&desktop->tree, NULL, degrees);
            restore_floating(&desktop->tree, &snapshot);
            snapshot_free(&snapshot);
            if (!ok) {
                snprintf(response, response_size, "err: no tree\n");
                return;
            }
            update_active_desktop(daemon);
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (argc == 3 && strcmp(argv[1], "-F") == 0) {
            FlipAxis axis;
            if (strcmp(argv[2], "horizontal") == 0) {
                axis = FLIP_HORIZONTAL;
            } else if (strcmp(argv[2], "vertical") == 0) {
                axis = FLIP_VERTICAL;
            } else {
                snprintf(response, response_size, "err: invalid axis\n");
                return;
            }
            FloatSnapshot snapshot;
            snapshot_init(&snapshot);
            capture_floating(&desktop->tree, &snapshot);
            bool ok = tree_flip(&desktop->tree, NULL, axis);
            restore_floating(&desktop->tree, &snapshot);
            snapshot_free(&snapshot);
            if (!ok) {
                snprintf(response, response_size, "err: no tree\n");
                return;
            }
            update_active_desktop(daemon);
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (argc == 2 && strcmp(argv[1], "-B") == 0) {
            flush_pending_desktop_switch(daemon);
            FloatSnapshot snapshot;
            snapshot_init(&snapshot);
            capture_floating(&desktop->tree, &snapshot);
            bool ok = tree_balance(&desktop->tree, NULL);
            restore_floating(&desktop->tree, &snapshot);
            snapshot_free(&snapshot);
            if (!ok) {
                snprintf(response, response_size, "err: no tree\n");
                return;
            }
            if (daemon->layout_mode == TREE_LAYOUT_MASTER_STACK) {
                daemon->master_ratio = 0.5;
            }
            update_active_desktop(daemon);
            state_save(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (argc == 3 && strcmp(argv[1], "-p") == 0) {
            if (strcmp(argv[2], "cancel") == 0) {
                desktop->has_preselect = false;
                desktop->preselect_window_id = 0;
                snprintf(response, response_size, "ok\n");
                return;
            }
            Direction dir;
            if (!parse_direction_arg(argv[2], &dir)) {
                snprintf(response, response_size, "err: invalid direction\n");
                return;
            }
            Node *focused = desktop_focused_node(desktop);
            if (focused == NULL) {
                snprintf(response, response_size, "err: no focused window\n");
                return;
            }
            desktop->has_preselect = true;
            desktop->preselect_dir = dir;
            desktop->preselect_window_id = focused->window_id;
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (argc == 3 && strcmp(argv[1], "-t") == 0) {
            Node *focused = desktop_focused_node(desktop);
            if (focused == NULL) {
                snprintf(response, response_size, "err: no focused window\n");
                return;
            }
            flush_pending_desktop_switch(daemon);
            bool was_floating = focused->floating;
            bool was_fullscreen =
                desktop->fullscreen_window_id == focused->window_id;
            bool raise_focused = false;
            if (strcmp(argv[2], "tiled") == 0) {
                if (was_fullscreen) {
                    exit_desktop_fullscreen(daemon, desktop);
                }
                mark_node_tiled(daemon, focused);
            } else if (strcmp(argv[2], "floating") == 0) {
                if (was_fullscreen) {
                    exit_desktop_fullscreen(daemon, desktop);
                    if (!focused->floating) {
                        update_active_desktop(daemon);
                    }
                }
                mark_node_floating(daemon, focused);
            } else if (strcmp(argv[2], "~floating") == 0 ||
                       strcmp(argv[2], "toggle-floating") == 0) {
                if (was_fullscreen) {
                    exit_desktop_fullscreen(daemon, desktop);
                    if (!focused->floating) {
                        update_active_desktop(daemon);
                    }
                }
                if (focused->floating) {
                    mark_node_tiled(daemon, focused);
                } else {
                    mark_node_floating(daemon, focused);
                }
            } else if (strcmp(argv[2], "fullscreen") == 0 ||
                       strcmp(argv[2], "monocle") == 0) {
                if (!was_fullscreen) {
                    exit_desktop_fullscreen(daemon, desktop);
                    enter_node_fullscreen(daemon, desktop, focused);
                }
                raise_focused = true;
            } else if (strcmp(argv[2], "~fullscreen") == 0 ||
                       strcmp(argv[2], "~monocle") == 0 ||
                       strcmp(argv[2], "toggle-fullscreen") == 0 ||
                       strcmp(argv[2], "toggle-monocle") == 0) {
                if (was_fullscreen) {
                    exit_desktop_fullscreen(daemon, desktop);
                } else {
                    exit_desktop_fullscreen(daemon, desktop);
                    enter_node_fullscreen(daemon, desktop, focused);
                    raise_focused = true;
                }
            } else {
                snprintf(response, response_size, "err: invalid mode\n");
                return;
            }
            update_active_desktop(daemon);
            if (raise_focused && focused->ax_ref != NULL) {
                focus_window(daemon, (AXUIElementRef)focused->ax_ref);
            }
            if (focused->floating != was_floating) {
                state_save(daemon);
            }
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (argc == 3 && strcmp(argv[1], "-d") == 0) {
            int target = -1;
            if (strcmp(argv[2], "last") == 0) {
                if (daemon->last_desktop < 0 ||
                    daemon->last_desktop >= DESKTOP_COUNT) {
                    snprintf(response, response_size, "err: no last desktop\n");
                    return;
                }
                target = daemon->last_desktop;
            } else if (!parse_desktop_arg(argv[2], &target)) {
                snprintf(response, response_size, "err: invalid desktop\n");
                return;
            }
            flush_pending_desktop_switch(daemon);
            if (!move_focused_to_desktop(daemon, target)) {
                snprintf(response, response_size, "err: move failed\n");
                return;
            }
            snprintf(response, response_size, "ok\n");
            return;
        }
    }

    snprintf(response, response_size, "err: unknown command\n");
}

static void send_all(int fd, const char *data, size_t length)
{
    while (length > 0) {
        ssize_t sent = send(fd, data, length, 0);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (sent == 0) {
            break;
        }
        data += sent;
        length -= (size_t)sent;
    }
}

static bool is_subscribe_command(const char *command)
{
    if (command == NULL) {
        return false;
    }
    while (*command == ' ' || *command == '\t' || *command == '\r' || *command == '\n') {
        command++;
    }
    const char *word = "subscribe";
    size_t length = strlen(word);
    if (strncmp(command, word, length) != 0) {
        return false;
    }
    const char *rest = command + length;
    while (*rest != '\0') {
        if (*rest != ' ' && *rest != '\t' && *rest != '\r' && *rest != '\n') {
            return false;
        }
        rest++;
    }
    return true;
}

static void subscribe_client(Daemon *daemon, int client_fd)
{
    set_cloexec(client_fd);
    int one = 1;
    (void)setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    int flags = fcntl(client_fd, F_GETFL, 0);
    if (flags < 0 || fcntl(client_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(client_fd);
        return;
    }

    int slot = -1;
    for (size_t i = 0; i < 8; i++) {
        if (daemon->subscribers[i] < 0) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        close(daemon->subscribers[0]);
        for (size_t i = 1; i < 8; i++) {
            daemon->subscribers[i - 1] = daemon->subscribers[i];
        }
        slot = 7;
    }
    daemon->subscribers[slot] = client_fd;

    char buf[128];
    format_status_line(daemon, buf, sizeof(buf));
    size_t length = strlen(buf);
    ssize_t sent = write(client_fd, buf, length);
    if (sent <= 0 || (size_t)sent != length) {
        close(client_fd);
        daemon->subscribers[slot] = -1;
        return;
    }
    snprintf(daemon->last_status, sizeof(daemon->last_status), "%s", buf);
}

static void socket_accept_callback(CFSocketRef socket_ref, CFSocketCallBackType type,
                                   CFDataRef address, const void *data, void *info)
{
    (void)socket_ref;
    (void)address;
    if (type != kCFSocketAcceptCallBack || data == NULL || info == NULL) {
        return;
    }

    Daemon *daemon = (Daemon *)info;
    int client_fd = *(const int *)data;
    if (client_fd < 0) {
        return;
    }
    set_cloexec(client_fd);

    int one = 1;
    (void)setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval timeout;
    timeout.tv_sec = 1;
    timeout.tv_usec = 0;
    (void)setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    char command[COMMAND_MAX];
    size_t used = 0;
    while (used + 1 < sizeof(command)) {
        ssize_t received = recv(client_fd, command + used, sizeof(command) - 1 - used, 0);
        if (received < 0 && errno == EINTR) {
            continue;
        }
        if (received <= 0) {
            break;
        }
        used += (size_t)received;
        command[used] = '\0';
        if (memchr(command, '\n', used) != NULL || memchr(command, '\0', used) != NULL) {
            break;
        }
    }
    command[used] = '\0';

    if (is_subscribe_command(command)) {
        subscribe_client(daemon, client_fd);
        return;
    }

    char response[RESPONSE_MAX];
    response[0] = '\0';
    handle_command(daemon, command, response, sizeof(response));
    if (response[0] != '\0') {
        send_all(client_fd, response, strlen(response));
    }
    close(client_fd);
}

static void scan_timer_callback(CFRunLoopTimerRef timer, void *info)
{
    (void)timer;
    Daemon *daemon = (Daemon *)info;
    if (daemon != NULL && daemon->running) {
        if (ax_pending_eui_restore_count() > 0) {
            (void)ax_flush_pending_eui_restores();
        }
        (void)sync_windows(daemon, false);
    }
}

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

static bool setup_signals(Daemon *daemon)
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

    struct sigaction ignore;
    memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    (void)sigaction(SIGPIPE, &ignore, NULL);
    (void)sigaction(SIGCHLD, &ignore, NULL);
    return true;
}

static bool setup_socket_server(Daemon *daemon)
{
    if (!resolve_socket_path(g_socket_path, sizeof(g_socket_path), true)) {
        fprintf(stderr,
                "bspm: socket path is unset or exceeds %zu bytes (set BSPM_SOCKET)\n",
                sizeof(g_socket_path) - 1);
        return false;
    }
    (void)unlink(g_socket_path);

    CFSocketContext context = {0, daemon, NULL, NULL, NULL};
    CFSocketRef socket_ref = CFSocketCreate(kCFAllocatorDefault, AF_UNIX, SOCK_STREAM, 0,
                                            kCFSocketAcceptCallBack,
                                            socket_accept_callback, &context);
    if (socket_ref == NULL) {
        g_socket_path[0] = '\0';
        return false;
    }
    set_cloexec(CFSocketGetNative(socket_ref));

    struct sockaddr_un address;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", g_socket_path);
    address.sun_len = (uint8_t)SUN_LEN(&address);
    socklen_t address_length = (socklen_t)SUN_LEN(&address);
    CFDataRef address_data = CFDataCreate(kCFAllocatorDefault,
                                          (const UInt8 *)&address,
                                          (CFIndex)address_length);
    if (address_data == NULL) {
        CFSocketInvalidate(socket_ref);
        CFRelease(socket_ref);
        g_socket_path[0] = '\0';
        return false;
    }

    mode_t old_umask = umask(0077);
    CFSocketError error = CFSocketSetAddress(socket_ref, address_data);
    (void)umask(old_umask);
    CFRelease(address_data);
    if (error != kCFSocketSuccess) {
        CFSocketInvalidate(socket_ref);
        CFRelease(socket_ref);
        (void)unlink(g_socket_path);
        g_socket_path[0] = '\0';
        return false;
    }
    (void)chmod(g_socket_path, 0600);
    set_cloexec(CFSocketGetNative(socket_ref));

    CFRunLoopSourceRef source = CFSocketCreateRunLoopSource(kCFAllocatorDefault, socket_ref, 0);
    if (source == NULL) {
        CFSocketInvalidate(socket_ref);
        CFRelease(socket_ref);
        (void)unlink(g_socket_path);
        g_socket_path[0] = '\0';
        return false;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
    daemon->server_socket = socket_ref;
    daemon->server_source = source;
    return true;
}

static bool setup_scan_timer(Daemon *daemon)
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

static bool bspmrc_is_executable(void)
{
    const char *home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        return false;
    }
    char script_path[PATH_MAX];
    int written = snprintf(script_path, sizeof(script_path),
                           "%s/.config/bspm/bspmrc", home);
    if (written <= 0 || (size_t)written >= sizeof(script_path)) {
        return false;
    }
    return access(script_path, X_OK) == 0;
}

static void launch_bspmrc(void)
{
    const char *home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        return;
    }
    char script_path[PATH_MAX];
    int written = snprintf(script_path, sizeof(script_path),
                           "%s/.config/bspm/bspmrc", home);
    if (written <= 0 || (size_t)written >= sizeof(script_path)) {
        return;
    }
    if (access(script_path, X_OK) != 0) {
        return;
    }
    pid_t pid = fork();
    if (pid < 0) {
        return;
    }
    if (pid != 0) {
        return;
    }
    (void)signal(SIGCHLD, SIG_DFL);
    (void)signal(SIGPIPE, SIG_DFL);

    char exe_path[PATH_MAX];
    uint32_t size = (uint32_t)sizeof(exe_path);
    if (_NSGetExecutablePath(exe_path, &size) == 0) {
        char *dir = dirname(exe_path);
        if (dir != NULL && dir[0] != '\0') {
            const char *old_path = getenv("PATH");
            char new_path[PATH_MAX * 2];
            int path_len;
            if (old_path != NULL && old_path[0] != '\0') {
                path_len = snprintf(new_path, sizeof(new_path), "%s:%s",
                                    dir, old_path);
            } else {
                path_len = snprintf(new_path, sizeof(new_path), "%s", dir);
            }
            if (path_len > 0 && (size_t)path_len < sizeof(new_path)) {
                (void)setenv("PATH", new_path, 1);
            }
        }
    }
    char *const args[] = {"/bin/sh", script_path, NULL};
    execv("/bin/sh", args);
    _exit(127);
}

static void bspmrc_timer_cb(CFRunLoopTimerRef timer, void *info)
{
    Daemon *d = (Daemon *)info;
    if (d != NULL && d->rc_timer == timer) {
        d->rc_timer = NULL;
    }
    CFRunLoopTimerInvalidate(timer);
    CFRelease(timer);
    launch_bspmrc();
}

static void schedule_bspmrc_launch(Daemon *d)
{
    if (d == NULL) {
        return;
    }
    if (d->rc_timer != NULL) {
        CFRunLoopTimerInvalidate(d->rc_timer);
        CFRelease(d->rc_timer);
        d->rc_timer = NULL;
    }
    CFRunLoopTimerContext context = {0, d, NULL, NULL, NULL};
    CFRunLoopTimerRef timer =
        CFRunLoopTimerCreate(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent(),
                             0.0, 0, 0, bspmrc_timer_cb, &context);
    if (timer == NULL) {
        launch_bspmrc();
        return;
    }
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    d->rc_timer = timer;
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

static void cancel_ffm_timer(Daemon *daemon)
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

static void sync_ffm_timer(Daemon *daemon)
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

static void cancel_display_reconfig_timer(Daemon *daemon)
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

static void display_reconfig_callback(CGDirectDisplayID display,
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

static void unobserve_all_walk(Daemon *daemon, Node *node)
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

static void restore_hidden_windows(Daemon *daemon)
{
    bool previous = daemon->is_applying_layout;
    daemon->is_applying_layout = true;
    ax_batch_begin();
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        if (i == daemon->active_desktop) {
            continue;
        }
        Desktop *desktop = &daemon->desktops[i];
        if (desktop->tree.root == NULL) {
            continue;
        }
        layout_tree_preserve(daemon, &desktop->tree);
        apply_visible_walk(daemon, desktop->tree.root, 0, (TreeRect){0.0, 0.0, 0.0, 0.0});
    }
    scratchpad_restore_all_visible(daemon);
    ax_batch_end();
    daemon->is_applying_layout = previous;
    daemon->self_apply_guard_until =
        CFAbsoluteTimeGetCurrent() + SELF_APPLY_GUARD_SEC;
}

static void cleanup_daemon(Daemon *daemon)
{
    workspace_observer_stop();
    cancel_switch_timer(daemon);
    cancel_resize_timer(daemon);
    cancel_move_timer(daemon);
    cancel_retry_sync_timer(daemon);
    cancel_focus_guard_timers(daemon);
    cancel_display_reconfig_timer(daemon);
    cancel_ffm_timer(daemon);
    if (daemon->rc_timer != NULL) {
        CFRunLoopTimerInvalidate(daemon->rc_timer);
        CFRelease(daemon->rc_timer);
        daemon->rc_timer = NULL;
    }
    (void)CGDisplayRemoveReconfigurationCallback(display_reconfig_callback, daemon);
    for (size_t i = 0; i < 8; i++) {
        if (daemon->subscribers[i] >= 0) {
            close(daemon->subscribers[i]);
            daemon->subscribers[i] = -1;
        }
    }
    if (daemon->scan_timer != NULL) {
        CFRunLoopTimerInvalidate(daemon->scan_timer);
        CFRelease(daemon->scan_timer);
        daemon->scan_timer = NULL;
    }
    if (daemon->server_source != NULL) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), daemon->server_source, kCFRunLoopCommonModes);
        CFRelease(daemon->server_source);
        daemon->server_source = NULL;
    }
    if (daemon->server_socket != NULL) {
        CFSocketInvalidate(daemon->server_socket);
        CFRelease(daemon->server_socket);
        daemon->server_socket = NULL;
    }
    if (g_socket_path[0] != '\0') {
        (void)unlink(g_socket_path);
        g_socket_path[0] = '\0';
    }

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

    for (int i = 0; i < DESKTOP_COUNT; i++) {
        unobserve_all_walk(daemon, daemon->desktops[i].tree.root);
    }
    free(daemon->tracked);
    daemon->tracked = NULL;
    daemon->tracked_count = 0;
    daemon->tracked_capacity = 0;

    for (size_t i = 0; i < daemon->observer_count; i++) {
        ax_observer_destroy(daemon->observers[i].observer);
    }
    free(daemon->observers);
    daemon->observers = NULL;
    daemon->observer_count = 0;
    daemon->observer_capacity = 0;

    for (int i = 0; i < DESKTOP_COUNT; i++) {
        release_node_refs(daemon->desktops[i].tree.root);
        tree_destroy(&daemon->desktops[i].tree);
        daemon->desktops[i].focused_window_id = 0;
        daemon->desktops[i].last_focused_window_id = 0;
        daemon->desktops[i].fullscreen_window_id = 0;
        daemon->desktops[i].has_preselect = false;
        daemon->desktops[i].preselect_window_id = 0;
    }
    for (int s = 0; s < SCRATCHPAD_SLOTS; s++) {
        scratchpad_clear_slot(daemon, s);
    }
}

static void add_default_rule(Daemon *daemon, const char *target, RuleState state)
{
    if (daemon->rule_count >= MAX_WINDOW_RULES) {
        return;
    }
    WindowRule *rule = &daemon->rules[daemon->rule_count++];
    memset(rule, 0, sizeof(*rule));
    snprintf(rule->target, sizeof(rule->target), "%s", target);
    rule->state = state;
    rule->desktop = -1;
}

static void load_default_rules(Daemon *daemon)
{
    static const struct {
        const char *target;
        RuleState state;
    } defaults[] = {
        { "com.raycast.macos", RULE_STATE_IGNORE },
        { "com.runningwithcrayons.Alfred", RULE_STATE_IGNORE },
        { "com.apple.Spotlight", RULE_STATE_IGNORE },
        { "com.apple.archiveutility", RULE_STATE_IGNORE },
        { "com.apple.ScreenContinuity", RULE_STATE_IGNORE },
        { "com.apple.systempreferences", RULE_STATE_FLOATING },
        { "com.apple.calculator", RULE_STATE_FLOATING },
        { "com.apple.DigitalColorMeter", RULE_STATE_FLOATING },
        { "com.apple.installer", RULE_STATE_FLOATING },
        { "com.apple.SoftwareUpdate", RULE_STATE_FLOATING },
    };
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
        add_default_rule(daemon, defaults[i].target, defaults[i].state);
    }
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    if (!ax_check_permissions()) {
        return 1;
    }

    Daemon daemon;
    memset(&daemon, 0, sizeof(daemon));
    daemon.active_desktop = 0;
    daemon.last_desktop = -1;
    daemon.applied_desktop = 0;
    daemon.switch_pending = false;
    daemon.last_apply_time = 0.0;
    daemon.switch_timer = NULL;
    daemon.park_cfg.corner = AX_PARK_BOTTOM_RIGHT;
    daemon.park_cfg.display_index = 0;
    daemon.top_padding_default = DEFAULT_TOP_PADDING;
    daemon.has_top_padding_builtin = false;
    daemon.top_padding_builtin = DEFAULT_TOP_PADDING;
    daemon.has_top_padding_external = false;
    daemon.top_padding_external = DEFAULT_TOP_PADDING;
    daemon.display_reconfig_timer = NULL;
    daemon.focus_follows_mouse = false;
    daemon.ffm_timer = NULL;
    daemon.ffm_has_last_pos = false;
    daemon.config_split_ratio = 0.5;
    daemon.layout_mode = TREE_LAYOUT_MASTER_STACK;
    daemon.master_ratio = 0.5;
    daemon.ignore_layout_events_until = 0.0;
    daemon.last_warn_time = 0.0;
    daemon.self_apply_guard_until = 0.0;
    daemon.resize_sync_timer = NULL;
    daemon.pending_resize_ax = NULL;
    daemon.rc_timer = NULL;
    daemon.shutting_down = false;
    daemon.restoring_state = false;
    daemon.last_destroy_pid = 0;
    daemon.last_destroy_time = 0.0;
    daemon.system_asleep = false;
    daemon.screen_locked = false;
    daemon.wake_grace_until = 0.0;
    daemon.running = true;
    for (size_t i = 0; i < 8; i++) {
        daemon.subscribers[i] = -1;
    }
    daemon.last_status[0] = '\0';

    update_screen_bounds(&daemon);
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        tree_init(&daemon.desktops[i].tree, daemon.screen_rect);
        daemon.desktops[i].focused_window_id = 0;
    }
    apply_effective_top_padding(&daemon);
    load_default_rules(&daemon);

    if (!setup_signals(&daemon)) {
        fputs("bspm: failed to initialize signal handling\n", stderr);
        cleanup_daemon(&daemon);
        return 1;
    }
    if (!setup_socket_server(&daemon)) {
        fprintf(stderr, "bspm: failed to create socket %s: %s\n", g_socket_path[0] != '\0' ? g_socket_path : "bspm.socket", strerror(errno));
        cleanup_daemon(&daemon);
        return 1;
    }
    if (!setup_scan_timer(&daemon)) {
        fputs("bspm: failed to create scan timer\n", stderr);
        cleanup_daemon(&daemon);
        return 1;
    }
    if (CGDisplayRegisterReconfigurationCallback(display_reconfig_callback, &daemon) !=
        kCGErrorSuccess) {
        fputs("bspm: failed to register display reconfiguration callback\n", stderr);
        cleanup_daemon(&daemon);
        return 1;
    }
    WorkspaceCallbacks ws_cbs = {
        .on_app_launch = ws_on_app_launch,
        .on_app_activate = ws_on_app_activate,
        .on_app_hide = ws_on_app_hide,
        .on_app_unhide = ws_on_app_unhide,
        .on_sleep = ws_on_sleep,
        .on_wake = ws_on_wake,
        .on_screen_lock = ws_on_screen_lock,
        .on_screen_unlock = ws_on_screen_unlock,
    };
    workspace_observer_start(&ws_cbs, &daemon);

    state_load(&daemon);
    daemon.restoring_state = true;
    (void)sync_windows(&daemon, true);
    daemon.restoring_state = false;
    ax_batch_begin();
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        if (i != daemon.active_desktop) {
            apply_desktop_frames(&daemon, i, false);
        }
    }
    apply_desktop_frames(&daemon, daemon.active_desktop, true);
    ax_batch_end();
    daemon.applied_desktop = daemon.active_desktop;
    daemon.last_apply_time = CFAbsoluteTimeGetCurrent();
    broadcast_status(&daemon);
    schedule_bspmrc_launch(&daemon);

    CFRunLoopRun();
    daemon.running = false;
    daemon.shutting_down = true;
    cancel_switch_timer(&daemon);
    cancel_resize_timer(&daemon);
    cancel_retry_sync_timer(&daemon);
    cancel_focus_guard_timers(&daemon);
    if (daemon.applied_desktop >= 0 &&
        daemon.applied_desktop < DESKTOP_COUNT) {
        daemon.active_desktop = daemon.applied_desktop;
    }
    restore_hidden_windows(&daemon);
    cleanup_daemon(&daemon);
    return 0;
}
