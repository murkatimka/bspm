#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "ax.h"
#include "tree.h"
#include "workspace.h"
#include "bspm_internal.h"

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
    if (!setup_socket_server(&daemon)) {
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
