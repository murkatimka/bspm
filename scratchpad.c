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

bool scratchpad_park_slot(Daemon *daemon, int slot)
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

    bool ok = true;
    if (!ax_window_is_minimized(sp->ax_ref)) {
        ParkRect restore;
        if (sp->has_frame && sp->frame.width > 0.0 &&
            sp->frame.height > 0.0) {
            restore = (ParkRect){sp->frame.x, sp->frame.y, sp->frame.width,
                                 sp->frame.height};
        } else {
            TreeRect r = scratchpad_compute_frame(daemon, sp);
            restore = (ParkRect){r.x, r.y, r.width, r.height};
        }
        pid_t park_pid = sp->pid;
        if (park_pid <= 0 &&
            AXUIElementGetPid(sp->ax_ref, &park_pid) != kAXErrorSuccess) {
            park_pid = 0;
        }
        bool recorded = false;
        if (park_pid > 0) {
            recorded = parked_ledger_record_park(daemon, sp->window_id,
                                                 park_pid, restore);
        }
        bool previous = daemon->is_applying_layout;
        daemon->is_applying_layout = true;
        ok = ax_move_only(sp->ax_ref, px, py);
        daemon->is_applying_layout = previous;
        if (ok) {
            ax_park_observe_move(&daemon->park_cfg, sp->ax_ref, px, py);
        } else if (recorded) {
            double fx = 0.0;
            double fy = 0.0;
            double fw = 0.0;
            double fh = 0.0;
            if (ax_get_window_frame(sp->ax_ref, &fx, &fy, &fw, &fh) &&
                !ax_is_frame_offscreen(&daemon->park_cfg, fx, fy, fw, fh,
                                       AX_PARK_SLIVER_PX)) {
                parked_ledger_forget_window(daemon, sp->window_id, true);
            }
        }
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

bool scratchpad_show_slot(Daemon *daemon, int slot)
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
    parked_ledger_forget_window(daemon, sp->window_id, true);
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    daemon->ignore_layout_events_until = now + LAYOUT_EVENT_COOLDOWN_SEC;
    daemon->self_apply_guard_until = now + SELF_APPLY_GUARD_SEC;
    focus_window(daemon, sp->ax_ref);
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
        if (ax_move_resize(sp->ax_ref,
                           CGRectMake(r.x, r.y, r.width, r.height))) {
            sp->visible = true;
            TrackedWindow *tracked = tracked_get(daemon, sp->window_id);
            if (tracked != NULL) {
                tracked->is_hidden = false;
            }
            parked_ledger_forget_window(daemon, sp->window_id, false);
        }
    }
    parked_ledger_flush(daemon);
}
