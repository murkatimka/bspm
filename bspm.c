#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sysexits.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ax.h"
#include "tree.h"
#include "workspace.h"
#include "bspm_internal.h"

static int acquire_instance_lock(Daemon *daemon)
{
    char dir[PATH_MAX];
    if (!resolve_bspm_dir(dir, sizeof(dir), true)) {
        fputs("bspm: failed to resolve lock directory\n", stderr);
        return 1;
    }
    char lock_path[PATH_MAX];
    int n = snprintf(lock_path, sizeof(lock_path), "%s/bspm.lock", dir);
    if (n <= 0 || (size_t)n >= sizeof(lock_path)) {
        fputs("bspm: lock file path is too long\n", stderr);
        return 1;
    }
    int fd = open(lock_path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        fprintf(stderr, "bspm: failed to open lock file %s: %s\n",
                lock_path, strerror(errno));
        return 1;
    }
    if (fchmod(fd, 0600) != 0) {
        fprintf(stderr, "bspm: failed to set lock file permissions: %s\n",
                strerror(errno));
        close(fd);
        return 1;
    }
    set_cloexec(fd);
    struct stat st;
    if (fstat(fd, &st) != 0) {
        fprintf(stderr, "bspm: failed to inspect lock file: %s\n",
                strerror(errno));
        close(fd);
        return 1;
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != getuid()) {
        fputs("bspm: lock file is not a regular file owned by the current user\n",
              stderr);
        close(fd);
        return 1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int err = errno;
        if (err == EWOULDBLOCK || err == EAGAIN) {
            fputs("bspm: another instance is already running\n", stderr);
            close(fd);
            return EX_TEMPFAIL;
        }
        fprintf(stderr, "bspm: failed to lock %s: %s\n",
                lock_path, strerror(err));
        close(fd);
        return 1;
    }
    daemon->lock_fd = fd;
    return 0;
}

static void replay_parked_ledger(ParkedLedger *ledger,
                                 const AxParkConfig *cfg,
                                 int *out_restored, int *out_failed)
{
    if (out_restored != NULL) {
        *out_restored = 0;
    }
    if (out_failed != NULL) {
        *out_failed = 0;
    }
    if (ledger == NULL) {
        return;
    }
    int restored = 0;
    int failed = 0;
    ParkRect displays[PARK_GEOM_MAX_DISPLAYS];
    size_t display_count =
        ax_get_active_display_bounds(displays, PARK_GEOM_MAX_DISPLAYS);
    ParkRect fallback = ax_get_main_display_bounds();

    size_t i = 0;
    while (i < ledger->count) {
        ParkedEntry entry = ledger->entries[i];
        bool drop = false;
        uint64_t sec = 0;
        uint64_t usec = 0;
        if (!ax_get_process_start_time(entry.pid, &sec, &usec) ||
            sec != entry.proc_start_sec || usec != entry.proc_start_usec) {
            drop = true;
        }
        AXUIElementRef window = NULL;
        if (!drop) {
            window = ax_copy_window_ref(entry.pid, entry.window_id);
            if (window == NULL) {
                drop = true;
            }
        }
        if (!drop) {
            double x = 0.0;
            double y = 0.0;
            double w = 0.0;
            double h = 0.0;
            if (!ax_get_window_frame(window, &x, &y, &w, &h)) {
                failed++;
            } else if (!ax_is_frame_offscreen(cfg, x, y, w, h,
                                              AX_PARK_SLIVER_PX)) {
                drop = true;
            } else {
                ParkRect saved = {entry.x, entry.y, entry.width,
                                  entry.height};
                ParkRect current = {x, y, w, h};
                double rx = 0.0;
                double ry = 0.0;
                if (parked_clamp_restore_point(saved, current, displays,
                                               display_count, fallback,
                                               &rx, &ry)) {
                    if (ax_move_only(window, rx, ry)) {
                        drop = true;
                        restored++;
                    } else {
                        failed++;
                    }
                } else {
                    failed++;
                }
            }
        }
        if (window != NULL) {
            CFRelease(window);
        }
        if (drop) {
            (void)parked_ledger_remove(ledger, entry.window_id);
        } else {
            i++;
        }
    }
    (void)parked_ledger_save(ledger);
    if (out_restored != NULL) {
        *out_restored = restored;
    }
    if (out_failed != NULL) {
        *out_failed = failed;
    }
}

static void warn_if_daemon_running(void)
{
    char dir[PATH_MAX];
    if (!resolve_bspm_dir(dir, sizeof(dir), false)) {
        return;
    }
    char lock_path[PATH_MAX];
    int n = snprintf(lock_path, sizeof(lock_path), "%s/bspm.lock", dir);
    if (n <= 0 || (size_t)n >= sizeof(lock_path)) {
        return;
    }
    int fd = open(lock_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    if (flock(fd, LOCK_SH | LOCK_NB) != 0 &&
        (errno == EWOULDBLOCK || errno == EAGAIN)) {
        fputs("bspm: warning: a live daemon instance appears to be running; "
              "--rescue may conflict with its layout management\n",
              stderr);
    } else {
        (void)flock(fd, LOCK_UN);
    }
    close(fd);
}

static int run_rescue(void)
{
    signal(SIGPIPE, SIG_IGN);
    warn_if_daemon_running();
    if (!ax_check_permissions()) {
        return 1;
    }

    signal(SIGALRM, SIG_DFL);
    alarm(10);

    ParkedLedger ledger;
    parked_ledger_init(&ledger);
    if (!parked_ledger_load(&ledger)) {
        parked_ledger_init(&ledger);
    }
    AxParkConfig cfg = { AX_PARK_BOTTOM_RIGHT, 0 };
    int ledger_restored = 0;
    int failed = 0;
    replay_parked_ledger(&ledger, &cfg, &ledger_restored, &failed);

    int scan_restored = 0;
    AxWindowList list;
    memset(&list, 0, sizeof(list));
    if (ax_list_windows(&list)) {
        ParkRect main_bounds = ax_get_main_display_bounds();
        size_t slot = 0;
        for (size_t i = 0; i < list.count; i++) {
            AXUIElementRef element = list.windows[i].element;
            if (element == NULL) {
                continue;
            }
            if (ax_window_is_minimized(element)) {
                continue;
            }
            double x = 0.0;
            double y = 0.0;
            double w = 0.0;
            double h = 0.0;
            if (!ax_get_window_frame(element, &x, &y, &w, &h)) {
                continue;
            }
            if (!ax_is_frame_offscreen(&cfg, x, y, w, h,
                                       AX_PARK_SLIVER_PX)) {
                continue;
            }
            double step = (double)(slot % 8) * 24.0;
            double tx = main_bounds.x + 24.0 + step;
            double ty = main_bounds.y + 24.0 + step;
            ParkRect saved = {tx, ty, w > 0.0 ? w : 400.0,
                              h > 0.0 ? h : 300.0};
            ParkRect current = {x, y, w, h};
            double rx = tx;
            double ry = ty;
            (void)parked_clamp_restore_point(saved, current, NULL, 0,
                                             main_bounds, &rx, &ry);
            if (ax_move_only(element, rx, ry)) {
                scan_restored++;
                slot++;
            } else {
                failed++;
            }
        }
        ax_window_list_destroy(&list);
    }

    int total_restored = ledger_restored + scan_restored;
    printf("bspm --rescue: restored %d window(s) (ledger=%d, scan=%d, "
           "failed=%d)\n",
           total_restored, ledger_restored, scan_restored, failed);
    alarm(0);
    return failed == 0 ? 0 : 1;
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
    cancel_restore_timer(daemon);
    cancel_ffm_timer(daemon);
    if (daemon->rc_timer != NULL) {
        CFRunLoopTimerInvalidate(daemon->rc_timer);
        CFRelease(daemon->rc_timer);
        daemon->rc_timer = NULL;
    }
    (void)CGDisplayRemoveReconfigurationCallback(display_reconfig_callback, daemon);
    cleanup_scan_timer(daemon);
    ipc_cleanup_server(daemon);

    cleanup_signals(daemon);

    for (int i = 0; i < DESKTOP_COUNT; i++) {
        unobserve_all_walk(daemon, daemon->desktops[i].tree.root);
    }
    tracked_cleanup(daemon);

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
    if (daemon->lock_fd >= 0) {
        close(daemon->lock_fd);
        daemon->lock_fd = -1;
    }
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        if (argc == 2 && strcmp(argv[1], "--rescue") == 0) {
            return run_rescue();
        }
        fputs("usage: bspm [--rescue]\n", stderr);
        return EX_USAGE;
    }
    Daemon daemon;
    memset(&daemon, 0, sizeof(daemon));
    daemon.lock_fd = -1;
    daemon.socket_bound = false;
    parked_ledger_init(&daemon.parked_ledger);
    daemon.parked_ledger_dirty = false;
    limbo_init(&daemon.limbo);
    int lock_status = acquire_instance_lock(&daemon);
    if (lock_status != 0) {
        return lock_status;
    }

    signal(SIGPIPE, SIG_IGN);
    if (!ax_check_permissions()) {
        if (daemon.lock_fd >= 0) {
            close(daemon.lock_fd);
            daemon.lock_fd = -1;
        }
        return 1;
    }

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
    daemon.restore_timer = NULL;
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
        tree_init(&daemon.desktops[i].tree, daemon.work_rect);
        daemon.desktops[i].focused_window_id = 0;
    }
    apply_effective_top_padding(&daemon);
    load_default_rules(&daemon);

    if (!setup_signals(&daemon)) {
        fputs("bspm: failed to initialize signal handling\n", stderr);
        cleanup_daemon(&daemon);
        return 1;
    }
    IpcServerResult socket_result = setup_socket_server(&daemon);
    if (socket_result != IPC_SERVER_OK) {
        if (socket_result == IPC_SERVER_ALREADY_RUNNING) {
            fputs("bspm: another instance is already running\n", stderr);
            cleanup_daemon(&daemon);
            return EX_TEMPFAIL;
        }
        const char *socket_path = ipc_socket_path();
        fprintf(stderr, "bspm: failed to create socket %s: %s\n", socket_path[0] != '\0' ? socket_path : "bspm.socket", strerror(errno));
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
        .on_app_terminate = ws_on_app_terminate,
        .on_sleep = ws_on_sleep,
        .on_wake = ws_on_wake,
        .on_screen_lock = ws_on_screen_lock,
        .on_screen_unlock = ws_on_screen_unlock,
        .on_screen_params_change = ws_on_screen_params_change,
    };
    workspace_observer_start(&ws_cbs, &daemon);

    if (!parked_ledger_load(&daemon.parked_ledger)) {
        parked_ledger_init(&daemon.parked_ledger);
    }
    replay_parked_ledger(&daemon.parked_ledger, &daemon.park_cfg, NULL, NULL);

    state_load(&daemon);
    restore_fsm_init(&daemon.restore_fsm, state_saved_window_count(),
                     !daemon_display_unavailable(&daemon),
                     CFAbsoluteTimeGetCurrent());
    daemon.restoring_state =
        restore_fsm_is_claiming(&daemon.restore_fsm);
    if (daemon.restore_fsm.phase == RESTORE_CLAIMING) {
        bool ran = sync_windows(&daemon, true);
        if (!ran && restore_fsm_is_claiming(&daemon.restore_fsm)) {
            double now = CFAbsoluteTimeGetCurrent();
            (void)restore_fsm_on_sync(&daemon.restore_fsm, 0, false, now);
            restore_schedule_timer(&daemon);
        }
    } else if (daemon.restore_fsm.phase == RESTORE_WAITING_DISPLAY) {
        restore_schedule_timer(&daemon);
    } else {
        if (!daemon_display_unavailable(&daemon)) {
            (void)sync_windows(&daemon, true);
        }
        restore_on_transition_done(&daemon);
    }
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
    signal(SIGALRM, SIG_DFL);
    alarm(5);
    cancel_switch_timer(&daemon);
    cancel_resize_timer(&daemon);
    cancel_retry_sync_timer(&daemon);
    cancel_focus_guard_timers(&daemon);
    cancel_restore_timer(&daemon);
    restore_fsm_force_done(&daemon.restore_fsm);
    daemon.restoring_state = false;
    if (daemon.applied_desktop >= 0 &&
        daemon.applied_desktop < DESKTOP_COUNT) {
        daemon.active_desktop = daemon.applied_desktop;
    }
    restore_hidden_windows(&daemon);
    cleanup_daemon(&daemon);
    alarm(0);
    return 0;
}
