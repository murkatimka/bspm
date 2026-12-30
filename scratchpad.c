#include "bspm_internal.h"

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>

bool parse_scratchpad_slot(const char *arg, int *out_slot)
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

int scratchpad_find_by_window_id(const Daemon *daemon, uint32_t window_id)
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

int scratchpad_find_by_ax(const Daemon *daemon, AXUIElementRef element)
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

void scratchpad_clear_slot(Daemon *daemon, int slot)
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
    scratchpad_fsm_clear(&sp->op_state, &sp->retry_count, &sp->suspended);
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

static pid_t scratchpad_slot_pid(const ScratchpadSlot *sp)
{
    if (sp == NULL) {
        return 0;
    }
    pid_t pid = sp->pid;
    if (pid <= 0 && sp->ax_ref != NULL &&
        AXUIElementGetPid(sp->ax_ref, &pid) != kAXErrorSuccess) {
        pid = 0;
    }
    return pid;
}

static bool scratchpad_process_alive(pid_t pid)
{
    if (pid <= 0) {
        return false;
    }
    uint64_t sec = 0;
    uint64_t usec = 0;
    return ax_get_process_start_time(pid, &sec, &usec);
}

static bool scratchpad_window_confirmed_onscreen(Daemon *daemon,
                                                 AXUIElementRef ax_ref)
{
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
    return ax_ref != NULL &&
           ax_get_window_frame(ax_ref, &x, &y, &w, &h) &&
           !ax_is_frame_offscreen(&daemon->park_cfg, x, y, w, h,
                                  AX_PARK_SLIVER_PX);
}

static void scratchpad_apply_success_guards(Daemon *daemon)
{
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    daemon->ignore_layout_events_until = now + LAYOUT_EVENT_COOLDOWN_SEC;
    daemon->self_apply_guard_until = now + SELF_APPLY_GUARD_SEC;
}

static void scratchpad_record_pending_failure(Daemon *daemon, int slot,
                                              bool schedule)
{
    ScratchpadSlot *sp = &daemon->scratchpads[slot];
    bool was_park = sp->op_state == SP_OP_PENDING_PARK;
    bool retry_left =
        scratchpad_fsm_record_failure(&sp->op_state, &sp->retry_count);
    if (!retry_left) {
        if (was_park &&
            scratchpad_window_confirmed_onscreen(daemon, sp->ax_ref)) {
            parked_ledger_forget_window(daemon, sp->window_id, true);
        }
        return;
    }
    if (schedule) {
        request_retry_layout(daemon, RETRY_SYNC_DELAY_SEC);
    }
}

static bool scratchpad_attempt_park(Daemon *daemon, int slot, bool schedule)
{
    ScratchpadSlot *sp = &daemon->scratchpads[slot];
    if (sp->window_id == 0 || sp->ax_ref == NULL) {
        return false;
    }
    pid_t pid = scratchpad_slot_pid(sp);
    bool app_hidden = pid > 0 && ax_pid_is_hidden(pid);
    bool minimized = ax_window_is_minimized(sp->ax_ref);
    if (app_hidden || minimized) {
        scratchpad_fsm_suspend(&sp->op_state, &sp->retry_count,
                               &sp->suspended);
        return false;
    }
    if (!ax_is_window_valid(sp->ax_ref)) {
        if (!scratchpad_process_alive(pid)) {
            parked_ledger_forget_window(daemon, sp->window_id, true);
            limbo_remove(&daemon->limbo, sp->window_id);
            scratchpad_clear_slot(daemon, slot);
            return false;
        }
        if (sp->op_state != SP_OP_PENDING_PARK) {
            scratchpad_fsm_request_park(&sp->op_state, &sp->retry_count);
        }
        scratchpad_record_pending_failure(daemon, slot, schedule);
        return false;
    }

    if (sp->visible) {
        double x = 0.0, y = 0.0, w = 0.0, h = 0.0;
        if (ax_get_window_frame(sp->ax_ref, &x, &y, &w, &h) &&
            !ax_is_frame_offscreen(&daemon->park_cfg, x, y, w, h,
                                   AX_PARK_SLIVER_PX) &&
            w >= 200.0 && h >= 150.0) {
            sp->frame = (TreeRect){x, y, w, h};
            sp->has_frame = true;
        }
    }

    double win_w = 0.0;
    if (daemon->park_cfg.corner == AX_PARK_BOTTOM_LEFT ||
        daemon->park_cfg.corner == AX_PARK_OUTER_LEFT) {
        if (sp->has_frame && sp->frame.width > 1.0) {
            win_w = sp->frame.width;
        } else {
            double live_w = 0.0;
            double live_h = 0.0;
            if (ax_get_window_size_live(sp->ax_ref, &live_w, &live_h)) {
                win_w = live_w;
            }
        }
    }
    double px = 0.0;
    double py = 0.0;
    (void)ax_get_park_point(&daemon->park_cfg, win_w, &px, &py);

    ParkRect restore;
    if (sp->has_frame && sp->frame.width > 0.0 &&
        sp->frame.height > 0.0) {
        restore = (ParkRect){sp->frame.x, sp->frame.y, sp->frame.width,
                             sp->frame.height};
    } else {
        TreeRect r = scratchpad_compute_frame(daemon, sp);
        restore = (ParkRect){r.x, r.y, r.width, r.height};
    }
    if (pid > 0) {
        (void)parked_ledger_record_park(daemon, sp->window_id, pid, restore);
    }

    bool previous = daemon->is_applying_layout;
    daemon->is_applying_layout = true;
    bool ok = ax_move_only(sp->ax_ref, px, py);
    daemon->is_applying_layout = previous;
    if (ok) {
        ax_park_observe_move(&daemon->park_cfg, sp->ax_ref, px, py);
        scratchpad_fsm_record_success(&sp->op_state, &sp->retry_count);
        sp->suspended = false;
        sp->visible = false;
        TrackedWindow *tracked = tracked_get(daemon, sp->window_id);
        if (tracked != NULL) {
            tracked->is_hidden = true;
        }
        scratchpad_apply_success_guards(daemon);
        return true;
    }

    if (sp->op_state != SP_OP_PENDING_PARK) {
        scratchpad_fsm_request_park(&sp->op_state, &sp->retry_count);
    }
    scratchpad_record_pending_failure(daemon, slot, schedule);
    TrackedWindow *tracked = tracked_get(daemon, sp->window_id);
    if (tracked != NULL) {
        tracked->is_hidden = false;
    }
    return false;
}

bool scratchpad_park_slot(Daemon *daemon, int slot)
{
    if (daemon == NULL || slot < 0 || slot >= SCRATCHPAD_SLOTS) {
        return false;
    }
    ScratchpadSlot *sp = &daemon->scratchpads[slot];
    if (sp->window_id == 0 || sp->ax_ref == NULL) {
        return false;
    }
    if (sp->op_state != SP_OP_PENDING_PARK) {
        scratchpad_fsm_request_park(&sp->op_state, &sp->retry_count);
    }
    return scratchpad_attempt_park(daemon, slot, true);
}

static bool scratchpad_attempt_show(Daemon *daemon, int slot,
                                    bool focus_on_success, bool schedule)
{
    ScratchpadSlot *sp = &daemon->scratchpads[slot];
    if (sp->window_id == 0 || sp->ax_ref == NULL) {
        return false;
    }
    pid_t pid = scratchpad_slot_pid(sp);
    bool app_hidden = pid > 0 && ax_pid_is_hidden(pid);
    bool minimized = ax_window_is_minimized(sp->ax_ref);
    if (app_hidden || minimized) {
        scratchpad_fsm_suspend(&sp->op_state, &sp->retry_count,
                               &sp->suspended);
        return false;
    }
    if (!ax_is_window_valid(sp->ax_ref)) {
        if (!scratchpad_process_alive(pid)) {
            parked_ledger_forget_window(daemon, sp->window_id, true);
            limbo_remove(&daemon->limbo, sp->window_id);
            scratchpad_clear_slot(daemon, slot);
            return false;
        }
        if (sp->op_state != SP_OP_PENDING_SHOW) {
            scratchpad_fsm_request_show(&sp->op_state, &sp->retry_count);
        }
        scratchpad_record_pending_failure(daemon, slot, schedule);
        return false;
    }

    TreeRect r = scratchpad_compute_frame(daemon, sp);
    bool previous = daemon->is_applying_layout;
    daemon->is_applying_layout = true;
    bool ok = ax_move_resize(sp->ax_ref, CGRectMake(r.x, r.y, r.width, r.height));
    daemon->is_applying_layout = previous;
    if (!ok) {
        if (sp->op_state != SP_OP_PENDING_SHOW) {
            scratchpad_fsm_request_show(&sp->op_state, &sp->retry_count);
        }
        scratchpad_record_pending_failure(daemon, slot, schedule);
        return false;
    }
    sp->frame = r;
    sp->has_frame = true;
    sp->visible = true;
    scratchpad_fsm_record_success(&sp->op_state, &sp->retry_count);
    sp->suspended = false;
    TrackedWindow *tracked = tracked_get(daemon, sp->window_id);
    if (tracked != NULL) {
        tracked->is_hidden = false;
    }
    parked_ledger_forget_window(daemon, sp->window_id, true);
    scratchpad_apply_success_guards(daemon);
    if (focus_on_success) {
        focus_window(daemon, sp->ax_ref);
    }
    return true;
}

bool scratchpad_show_slot(Daemon *daemon, int slot)
{
    if (daemon == NULL || slot < 0 || slot >= SCRATCHPAD_SLOTS) {
        return false;
    }
    ScratchpadSlot *sp = &daemon->scratchpads[slot];
    if (sp->window_id == 0 || sp->ax_ref == NULL) {
        return false;
    }
    if (sp->op_state != SP_OP_PENDING_SHOW) {
        scratchpad_fsm_request_show(&sp->op_state, &sp->retry_count);
    }
    return scratchpad_attempt_show(daemon, slot, true, true);
}

void scratchpad_process_pending(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    bool need_retry = false;
    for (int s = 0; s < SCRATCHPAD_SLOTS; s++) {
        ScratchpadSlot *sp = &daemon->scratchpads[s];
        if (sp->window_id == 0 || sp->ax_ref == NULL || sp->suspended) {
            continue;
        }
        if (sp->op_state == SP_OP_IDLE) {
            continue;
        }
        if (sp->retry_count >= SCRATCHPAD_MAX_RETRIES) {
            ScratchpadOpState previous = sp->op_state;
            sp->op_state = SP_OP_IDLE;
            if (previous == SP_OP_PENDING_PARK &&
                scratchpad_window_confirmed_onscreen(daemon, sp->ax_ref)) {
                parked_ledger_forget_window(daemon, sp->window_id, true);
            }
            continue;
        }
        if (sp->op_state == SP_OP_PENDING_SHOW) {
            if (!scratchpad_attempt_show(daemon, s, true, false) &&
                sp->op_state == SP_OP_PENDING_SHOW && !sp->suspended) {
                need_retry = true;
            }
        } else if (sp->op_state == SP_OP_PENDING_PARK) {
            if (!scratchpad_attempt_park(daemon, s, false) &&
                sp->op_state == SP_OP_PENDING_PARK && !sp->suspended) {
                need_retry = true;
            }
        }
    }
    if (need_retry) {
        request_retry_layout(daemon, RETRY_SYNC_DELAY_SEC);
    }
}

bool scratchpad_reattach_from_limbo(Daemon *daemon, int slot,
                                    const LimboEntry *entry, pid_t pid,
                                    AXUIElementRef element)
{
    if (daemon == NULL || slot < 0 || slot >= SCRATCHPAD_SLOTS ||
        entry == NULL || element == NULL || entry->window_id == 0) {
        return false;
    }
    ScratchpadSlot *sp = &daemon->scratchpads[slot];
    if (sp->window_id != 0 && sp->window_id != entry->window_id) {
        return false;
    }
    if (sp->ax_ref != NULL) {
        CFRelease(sp->ax_ref);
        sp->ax_ref = NULL;
    }
    sp->window_id = entry->window_id;
    sp->pid = pid;
    sp->ax_ref = (AXUIElementRef)CFRetain(element);
    sp->visible = !entry->was_hidden;
    sp->has_frame = entry->has_saved_frame;
    sp->frame = entry->has_saved_frame
                    ? (TreeRect){entry->saved_frame.x,
                                 entry->saved_frame.y,
                                 entry->saved_frame.width,
                                 entry->saved_frame.height}
                    : (TreeRect){0.0, 0.0, 0.0, 0.0};
    scratchpad_fsm_clear(&sp->op_state, &sp->retry_count, &sp->suspended);
    observe_window(daemon, sp->window_id, pid, element);
    TrackedWindow *tracked = tracked_get(daemon, sp->window_id);
    if (tracked != NULL) {
        if (entry->has_saved_frame) {
            tracked->saved_frame = sp->frame;
            tracked->has_saved_frame = true;
        }
        tracked->is_hidden = !sp->visible;
    }
    return true;
}

bool scratchpad_unmark_slot(Daemon *daemon, int slot)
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
    scratchpad_fsm_clear(&sp->op_state, &sp->retry_count, &sp->suspended);
    limbo_remove(&daemon->limbo, window_id);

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

bool scratchpad_mark_focused(Daemon *daemon, int slot)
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
        !ax_is_frame_offscreen(&daemon->park_cfg, x, y, w, h,
                               AX_PARK_SLIVER_PX) &&
        w >= 200.0 && h >= 150.0) {
        saved = (TreeRect){x, y, w, h};
        has_saved = true;
    }

    focused->ax_ref = NULL;
    FloatSnapshot snapshot;
    snapshot_init(&snapshot);
    capture_floating(&desktop->tree, &snapshot);
    /* Do not reorder: node leaves tree before slot owns window; tracked_set later. */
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
    scratchpad_fsm_clear(&sp->op_state, &sp->retry_count, &sp->suspended);
    limbo_remove(&daemon->limbo, window_id);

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

void scratchpad_on_display_reconfig(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    ax_invalidate_park_cache();
    bool need_retry = false;
    for (int s = 0; s < SCRATCHPAD_SLOTS; s++) {
        ScratchpadSlot *sp = &daemon->scratchpads[s];
        if (sp->window_id == 0 || sp->ax_ref == NULL || sp->suspended) {
            continue;
        }
        if (sp->visible) {
            if (!scratchpad_attempt_show(daemon, s, false, false) &&
                sp->op_state == SP_OP_PENDING_SHOW && !sp->suspended) {
                need_retry = true;
            }
        } else {
            if (!scratchpad_attempt_park(daemon, s, false) &&
                sp->op_state == SP_OP_PENDING_PARK && !sp->suspended) {
                need_retry = true;
            }
        }
    }
    if (need_retry) {
        request_retry_layout(daemon, RETRY_SYNC_DELAY_SEC);
    }
}

void scratchpad_restore_all_visible(Daemon *daemon)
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
        bool previous = daemon->is_applying_layout;
        daemon->is_applying_layout = true;
        bool ok = ax_move_resize(sp->ax_ref,
                                 CGRectMake(r.x, r.y, r.width, r.height));
        daemon->is_applying_layout = previous;
        if (ok) {
            sp->frame = r;
            sp->has_frame = true;
            sp->visible = true;
            scratchpad_fsm_record_success(&sp->op_state, &sp->retry_count);
            sp->suspended = false;
            TrackedWindow *tracked = tracked_get(daemon, sp->window_id);
            if (tracked != NULL) {
                tracked->is_hidden = false;
            }
            parked_ledger_forget_window(daemon, sp->window_id, false);
        }
    }
    parked_ledger_flush(daemon);
}
