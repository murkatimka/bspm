#ifndef BSPM_INTERNAL_H
#define BSPM_INTERNAL_H

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ApplicationServices/ApplicationServices.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "ax.h"
#include "limbo.h"
#include "parked_ledger.h"
#include "restore_fsm.h"
#include "tree.h"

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
#define FAST_RETRY_SYNC_DELAY_SEC 0.015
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
    ScratchpadOpState op_state;
    int retry_count;
    bool suspended;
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
    double learned_min_w;
    double learned_min_h;
    double last_applied_w;
    double last_applied_h;
    bool has_cached_app_id;
    bool has_cached_title;
    char app_id[128];
    char title[256];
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
    size_t list_index;
    size_t saved_index;
    bool has_saved;
    bool eligible;
    char title[256];
    char app_id[128];
} RestoreOrderEntry;

typedef struct {
    Node *node;
    double ratio;
} RatioSnapshotEntry;

typedef struct {
    RatioSnapshotEntry entries[MAX_RATIO_SNAPSHOT];
    size_t count;
} RatioSnapshot;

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
    TreeRect work_rect;
    double screen_top_inset;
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
    RestoreFsm restore_fsm;
    CFRunLoopTimerRef restore_timer;
    pid_t last_destroy_pid;
    CFAbsoluteTime last_destroy_time;

    CFRunLoopTimerRef retry_sync_timer;
    int retry_sync_attempts;
    bool retry_needed;
    bool retry_layout_needed;
    bool last_sync_changed;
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
    bool socket_bound;
    int lock_fd;
    CFRunLoopTimerRef scan_timer;
    CFSocketRef signal_socket;
    CFRunLoopSourceRef signal_source;
    bool running;
    bool syncing;
    bool is_applying_layout;

    ScratchpadSlot scratchpads[SCRATCHPAD_SLOTS];

    ParkedLedger parked_ledger;
    bool parked_ledger_dirty;
    LimboList limbo;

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

/* layout.c */
Node *find_node_anywhere(Daemon *daemon, uint32_t window_id, int *desktop_index);
void collect_leaf_ids_walk(const Node *node, WindowIdList *list);
void apply_effective_top_padding(Daemon *daemon);
bool sync_created_window(Daemon *daemon, AXUIElementRef element);
void update_screen_bounds(Daemon *daemon);
void snapshot_init(FloatSnapshot *snapshot);
void snapshot_free(FloatSnapshot *snapshot);
void capture_floating(const Tree *tree, FloatSnapshot *snapshot);
void restore_floating(Tree *tree, const FloatSnapshot *snapshot);
Node *desktop_insert_target(Desktop *desktop);
void desktop_set_focus(Desktop *desktop, uint32_t window_id);
Node *desktop_focused_node(Desktop *desktop);
Node *insert_window(Daemon *daemon, Desktop *desktop, Node *target,
                    uint32_t window_id, AXUIElementRef element,
                    bool floating, const TreeRect *floating_rect);
void remove_window_node(Daemon *daemon, int desktop_index, Node *node);
void focus_window(Daemon *daemon, AXUIElementRef element);
void update_active_desktop(Daemon *daemon);
void release_node_refs(Node *node);

size_t count_tiling_leaves(const Node *node);
bool ascii_case_equal(const char *a, const char *b);
bool apply_desktop_frames(Daemon *daemon, int desktop_index, bool active);
double effective_top_padding(const Daemon *daemon);
bool active_desktop_has_min_size_overflow(Daemon *d);
bool active_desktop_violates_learned_min_size(Daemon *d);
void relayout_desktop_tree(Daemon *daemon, int desktop_index);
Node *find_node_by_ax_element(Daemon *daemon, AXUIElementRef element,
                              int *desktop_index);
bool node_is_visible_window(Daemon *daemon, Node *node);
bool active_desktop_has_visible_window(Daemon *daemon);
pid_t node_pid(Daemon *daemon, Node *node);
void update_focus_from_element(Daemon *daemon, AXUIElementRef element,
                               pid_t event_pid, bool is_app_activation);
bool sync_windows(Daemon *daemon, bool initial);
bool resolve_target_node(Daemon *daemon, Desktop *desktop, Node *current,
                         const char *arg, Node **target);
void reconfigure_displays(Daemon *daemon);
void cancel_switch_timer(Daemon *daemon);
void flush_pending_desktop_switch(Daemon *daemon);
void switch_desktop(Daemon *daemon, int target);
bool repark_hidden_windows(Daemon *daemon);
bool repark_inactive_desktop_walk(Daemon *daemon, Node *node);
bool resize_focused_node(Daemon *daemon, Desktop *desktop, Node *leaf,
                         const char *edge, double dx, double dy,
                         Node **out_ancestor, double *out_prev_ratio);
double master_stack_usable_height(const Tree *tree, size_t stack_count);
double master_stack_usable_width(const Tree *tree);
Node *select_vertical_resize_target(Daemon *daemon, Desktop *desktop);
void capture_ratio_snapshot(Node *root, RatioSnapshot *snapshot);
void restore_ratio_snapshot(const RatioSnapshot *snapshot);
void cancel_resize_timer(Daemon *d);
void cancel_move_timer(Daemon *d);
void handle_window_moved(Daemon *daemon, AXUIElementRef element);
void handle_window_resized(Daemon *daemon, AXUIElementRef element);
bool move_focused_to_desktop(Daemon *daemon, int target_index);
void mark_node_floating(Daemon *daemon, Node *node);
void mark_node_tiled(Daemon *daemon, Node *node);
void enter_node_fullscreen(Daemon *daemon, Desktop *desktop, Node *node);
void exit_desktop_fullscreen(Daemon *daemon, Desktop *desktop);
void ensure_active_focus_after_change(Daemon *daemon,
                                      uint32_t previous_focus_id);
bool apply_rule_to_existing_windows(Daemon *daemon, const WindowRule *rule);
bool reapply_rules_to_existing_windows(Daemon *daemon);
bool bspmrc_is_executable(void);
void schedule_bspmrc_launch(Daemon *d);
void restore_hidden_windows(Daemon *daemon);
void load_default_rules(Daemon *daemon);
bool parked_ledger_record_park(Daemon *daemon, uint32_t window_id,
                               pid_t pid, ParkRect frame);
void parked_ledger_forget_window(Daemon *daemon, uint32_t window_id,
                                 bool flush_now);
void parked_ledger_flush(Daemon *daemon);

/* events.c */
void cleanup_signals(Daemon *daemon);
void detach_node_notifications(Daemon *daemon, Node *node, pid_t pid);
bool rebind_node_ax_ref(Daemon *daemon, Node *node,
                        AXUIElementRef element, pid_t pid);
void unobserve_window(Daemon *daemon, Node *node);
void observe_window(Daemon *daemon, uint32_t window_id, pid_t pid,
                    AXUIElementRef element);
void unobserve_all_walk(Daemon *daemon, Node *node);
void cancel_pending_focus_desktop_timer(Daemon *daemon);
void cancel_focus_guard_timers(Daemon *daemon);
bool schedule_pending_focus_desktop_timer(Daemon *daemon, uint32_t window_id,
                                          int desktop_index, pid_t pid,
                                          CFAbsoluteTime now);
void record_window_destroyed(Daemon *daemon, pid_t pid);
void cancel_retry_sync_timer(Daemon *daemon);
void request_retry_sync(Daemon *daemon, double delay);
void request_retry_layout(Daemon *daemon, double delay);
void cancel_display_reconfig_timer(Daemon *daemon);
void display_reconfig_callback(CGDirectDisplayID display,
                               CGDisplayChangeSummaryFlags flags,
                               void *user_info);
void cancel_restore_timer(Daemon *daemon);
void restore_schedule_timer(Daemon *daemon);
void restore_on_display_available(Daemon *daemon);
void restore_on_transition_done(Daemon *daemon);
void cancel_ffm_timer(Daemon *daemon);
void sync_ffm_timer(Daemon *daemon);
bool setup_signals(Daemon *daemon);
bool daemon_display_unavailable(const Daemon *daemon);
void ws_on_app_launch(pid_t pid, void *ctx);
void ws_on_app_activate(pid_t pid, void *ctx);
void ws_on_app_hide(pid_t pid, void *ctx);
bool tracked_copy_app_id_for_pid(const Daemon *daemon, pid_t pid, char *out, size_t cap);
void ws_on_app_unhide(pid_t pid, void *ctx);
void ws_on_app_terminate(pid_t pid, void *ctx);
void ws_on_screen_params_change(void *ctx);
void ws_on_sleep(void *ctx);
void ws_on_wake(void *ctx);
void ws_on_screen_lock(void *ctx);
void ws_on_screen_unlock(void *ctx);
bool setup_scan_timer(Daemon *daemon);
void cleanup_scan_timer(Daemon *daemon);

/* ipc.c */
typedef enum {
    IPC_SERVER_OK = 0,
    IPC_SERVER_ALREADY_RUNNING,
    IPC_SERVER_ERROR
} IpcServerResult;
IpcServerResult setup_socket_server(Daemon *daemon);
void ipc_cleanup_server(Daemon *daemon);
const char *ipc_socket_path(void);
void set_cloexec(int fd);
void broadcast_status(Daemon *d);
void broadcast_warning(Daemon *d, const char *msg);
bool parse_double_arg(const char *text, double *value);
bool parse_desktop_arg(const char *text, int *index);
bool parse_direction_arg(const char *text, Direction *direction);
bool parse_park_corner_arg(const char *text, AxParkCorner *corner);
const char *park_corner_name(AxParkCorner corner);
bool parse_park_display_arg(const char *text, int *display);

/* state.c */
size_t state_saved_window_count(void);
SavedWindow *state_saved_window_at(size_t index);
void resolve_app_id(pid_t pid, char *out, size_t cap);
bool saved_pid_matches_app(const SavedWindow *saved, pid_t pid,
                           const char *app_id);
bool saved_app_matches(const SavedWindow *saved, const char *app_id);
SavedWindow *find_saved_window(pid_t pid, const char *app_id,
                               const char *title);
int compare_restore_order(const void *a, const void *b);
void sanitize_title(const char *src, char *dst, size_t cap);
bool resolve_bspm_dir(char *out, size_t out_size, bool ensure_dir);
void state_save(Daemon *d);
void state_load(Daemon *d);
void state_clear_saved_windows(void);

/* scratchpad.c */
bool parse_scratchpad_slot(const char *arg, int *out_slot);
int scratchpad_find_by_window_id(const Daemon *daemon, uint32_t window_id);
int scratchpad_find_by_ax(const Daemon *daemon, AXUIElementRef element);
void scratchpad_clear_slot(Daemon *daemon, int slot);
bool scratchpad_park_slot(Daemon *daemon, int slot);
bool scratchpad_show_slot(Daemon *daemon, int slot);
bool scratchpad_unmark_slot(Daemon *daemon, int slot);
bool scratchpad_mark_focused(Daemon *daemon, int slot);
void scratchpad_on_display_reconfig(Daemon *daemon);
void scratchpad_restore_all_visible(Daemon *daemon);
void scratchpad_process_pending(Daemon *daemon);
bool scratchpad_reattach_from_limbo(Daemon *daemon, int slot,
                                    const LimboEntry *entry, pid_t pid,
                                    AXUIElementRef element);

/* tracked.c */
void tracked_set(Daemon *daemon, uint32_t window_id, pid_t pid);
TrackedWindow *tracked_get(Daemon *daemon, uint32_t window_id);
bool tracked_get_pid(const Daemon *daemon, uint32_t window_id, pid_t *pid);
void tracked_remove(Daemon *daemon, uint32_t window_id);
void tracked_prune_stale(Daemon *daemon);
void tracked_cleanup(Daemon *daemon);
bool ignored_cache_contains(const Daemon *daemon, uint32_t window_id);
bool ignored_cache_add(Daemon *daemon, uint32_t window_id);
void ignored_cache_clear(Daemon *daemon);
void ignored_cache_prune(Daemon *daemon, const uint32_t *live_ids, size_t live_count);

#endif /* BSPM_INTERNAL_H */
