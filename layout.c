#include "bspm_internal.h"
#include "workspace.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ApplicationServices/ApplicationServices.h>

#include <ctype.h>
#include <libgen.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <signal.h>
#include <crt_externs.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

bool parked_ledger_record_park(Daemon *daemon, uint32_t window_id,
                               pid_t pid, ParkRect frame)
{
    if (daemon == NULL || window_id == 0 || pid <= 0) {
        return false;
    }
    ParkedEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.window_id = window_id;
    entry.pid = pid;
    if (!ax_get_process_start_time(pid, &entry.proc_start_sec,
                                   &entry.proc_start_usec)) {
        entry.proc_start_sec = 0;
        entry.proc_start_usec = 0;
    }
    TrackedWindow *tracked = tracked_get(daemon, window_id);
    if (tracked != NULL && tracked->app_id[0] != '\0') {
        snprintf(entry.app_id, sizeof(entry.app_id), "%s", tracked->app_id);
    } else {
        resolve_app_id(pid, entry.app_id, sizeof(entry.app_id));
    }
    entry.x = frame.x;
    entry.y = frame.y;
    entry.width = frame.width;
    entry.height = frame.height;
    if (!parked_ledger_upsert(&daemon->parked_ledger, &entry)) {
        return false;
    }
    if (parked_ledger_save(&daemon->parked_ledger)) {
        daemon->parked_ledger_dirty = false;
    } else {
        daemon->parked_ledger_dirty = true;
    }
    return true;
}

void parked_ledger_forget_window(Daemon *daemon, uint32_t window_id,
                                 bool flush_now)
{
    if (daemon == NULL || window_id == 0) {
        return;
    }
    if (parked_ledger_remove(&daemon->parked_ledger, window_id)) {
        daemon->parked_ledger_dirty = true;
    }
    if (flush_now) {
        parked_ledger_flush(daemon);
    }
}

void parked_ledger_flush(Daemon *daemon)
{
    if (daemon == NULL || !daemon->parked_ledger_dirty) {
        return;
    }
    if (parked_ledger_save(&daemon->parked_ledger)) {
        daemon->parked_ledger_dirty = false;
    }
}

size_t count_tiling_leaves(const Node *node)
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

void snapshot_init(FloatSnapshot *snapshot)
{
    snapshot->items = NULL;
    snapshot->count = 0;
    snapshot->capacity = 0;
}

void snapshot_free(FloatSnapshot *snapshot)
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

void capture_floating(const Tree *tree, FloatSnapshot *snapshot)
{
    capture_floating_walk(tree->root, snapshot);
}

void restore_floating(Tree *tree, const FloatSnapshot *snapshot)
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

void release_node_refs(Node *node)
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

Node *desktop_insert_target(Desktop *desktop)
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

void desktop_set_focus(Desktop *desktop, uint32_t window_id)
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

Node *desktop_focused_node(Desktop *desktop)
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

double effective_top_padding(const Daemon *daemon)
{
    if (daemon == NULL) {
        return DEFAULT_TOP_PADDING;
    }
    double pad = daemon->top_padding_default;
    if (daemon->main_display_is_builtin && daemon->has_top_padding_builtin) {
        pad = daemon->top_padding_builtin;
    } else if (!daemon->main_display_is_builtin && daemon->has_top_padding_external) {
        pad = daemon->top_padding_external;
    }
    if (pad < 0.0) {
        pad = 0.0;
    }
    if (daemon->screen_top_inset > pad) {
        pad = daemon->screen_top_inset;
    }
    return pad;
}

void apply_effective_top_padding(Daemon *daemon)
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

void update_screen_bounds(Daemon *daemon)
{
    CGDirectDisplayID main_id = CGMainDisplayID();
    CGRect bounds = CGDisplayBounds(main_id);
    double top_inset = 0.0;
    double left_inset = 0.0;
    double bottom_inset = 0.0;
    double right_inset = 0.0;
    (void)workspace_get_main_screen_insets(&top_inset, &left_inset,
                                           &bottom_inset, &right_inset);
    daemon->main_display_is_builtin = CGDisplayIsBuiltin(main_id) != 0;
    daemon->screen_rect.x = bounds.origin.x;
    daemon->screen_rect.y = bounds.origin.y;
    daemon->screen_rect.width = bounds.size.width;
    daemon->screen_rect.height = bounds.size.height;
    daemon->screen_max_x = bounds.origin.x + bounds.size.width;
    daemon->screen_max_y = bounds.origin.y + bounds.size.height;
    daemon->screen_top_inset = top_inset;
    double work_w = bounds.size.width - left_inset - right_inset;
    double work_h = bounds.size.height - bottom_inset;
    daemon->work_rect.x = bounds.origin.x + left_inset;
    daemon->work_rect.y = bounds.origin.y;
    daemon->work_rect.width = work_w > 0.0 ? work_w : 0.0;
    daemon->work_rect.height = work_h > 0.0 ? work_h : 0.0;
}

Node *find_node_anywhere(Daemon *daemon, uint32_t window_id, int *desktop_index)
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

bool ascii_case_equal(const char *a, const char *b)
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

Node *insert_window(Daemon *daemon, Desktop *desktop, Node *target,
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

void remove_window_node(Daemon *daemon, int desktop_index, Node *node)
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
            tracked->saved_frame.width > 1.0) {
            win_w = tracked->saved_frame.width;
        } else if (node->rect.width > 1.0) {
            win_w = node->rect.width;
        }
        if (win_w <= 1.0 && node->ax_ref != NULL) {
            double live_w = 0.0;
            double live_h = 0.0;
            if (ax_get_window_size_live((AXUIElementRef)node->ax_ref,
                                        &live_w, &live_h) &&
                live_w > 1.0) {
                win_w = live_w;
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
    if (node->floating && tracked != NULL && tracked->has_saved_frame &&
        tracked->saved_frame.width > 0.0 &&
        tracked->saved_frame.height > 0.0) {
        saved = tracked->saved_frame;
        have_saved = true;
    }
    if (node->floating && tracked != NULL && !tracked->is_hidden &&
        node->ax_ref != NULL) {
        double x = 0.0;
        double y = 0.0;
        double w = 0.0;
        double h = 0.0;
        if (ax_get_window_frame((AXUIElementRef)node->ax_ref, &x, &y, &w, &h) &&
            !ax_is_frame_offscreen(&daemon->park_cfg, x, y, w, h,
                                   AX_PARK_SLIVER_PX)) {
            saved.x = x;
            saved.y = y;
            saved.width = w;
            saved.height = h;
            have_saved = true;
        }
    }
    if (!have_saved && node->rect.width > 0.0 && node->rect.height > 0.0) {
        saved = node->rect;
        have_saved = true;
    }
    if (!have_saved && node->ax_ref != NULL) {
        double x = 0.0;
        double y = 0.0;
        double w = 0.0;
        double h = 0.0;
        if (ax_get_window_frame((AXUIElementRef)node->ax_ref, &x, &y, &w, &h) &&
            w > 0.0 && h > 0.0) {
            saved = (TreeRect){x, y, w, h};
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
        bool recorded = false;
        if (have_saved) {
            pid_t pid = 0;
            if (tracked != NULL && tracked->pid > 0) {
                pid = tracked->pid;
            } else if (AXUIElementGetPid((AXUIElementRef)node->ax_ref,
                                         &pid) != kAXErrorSuccess) {
                pid = 0;
            }
            if (pid > 0) {
                ParkRect restore = {saved.x, saved.y, saved.width,
                                    saved.height};
                recorded = parked_ledger_record_park(daemon, node->window_id,
                                                     pid, restore);
            }
        }
        bool previous = daemon->is_applying_layout;
        daemon->is_applying_layout = true;
        ok = ax_move_only((AXUIElementRef)node->ax_ref, px, py);
        daemon->is_applying_layout = previous;
        if (ok) {
            ax_park_observe_move(&daemon->park_cfg,
                                 (AXUIElementRef)node->ax_ref, px, py);
        } else if (recorded) {
            double fx = 0.0;
            double fy = 0.0;
            double fw = 0.0;
            double fh = 0.0;
            if (ax_get_window_frame((AXUIElementRef)node->ax_ref,
                                    &fx, &fy, &fw, &fh) &&
                !ax_is_frame_offscreen(&daemon->park_cfg, fx, fy, fw, fh,
                                       AX_PARK_SLIVER_PX)) {
                parked_ledger_forget_window(daemon, node->window_id, true);
            }
        }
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
            request_retry_layout(daemon, RETRY_SYNC_DELAY_SEC);
        }
    } else if (!ok) {
        request_retry_layout(daemon, RETRY_SYNC_DELAY_SEC);
    }
    daemon->self_apply_guard_until =
        CFAbsoluteTimeGetCurrent() + SELF_APPLY_GUARD_SEC;
    return ok;
}

void focus_window(Daemon *daemon, AXUIElementRef element)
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

static bool apply_visible_leaf(Daemon *daemon, Node *node,
                               uint32_t fs_window_id, TreeRect fs_rect)
{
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
        bool moved = ax_move_resize((AXUIElementRef)node->ax_ref,
                                    CGRectMake(fs_rect.x, fs_rect.y,
                                               fs_rect.width, fs_rect.height));
        if (moved) {
            parked_ledger_forget_window(daemon, node->window_id, false);
        }
        return moved;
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
            parked_ledger_forget_window(daemon, node->window_id, false);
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
    if (tracked != NULL) {
        tracked->last_applied_w = r.width;
        tracked->last_applied_h = r.height;
    }
    bool moved = ax_move_resize((AXUIElementRef)node->ax_ref,
                                CGRectMake(r.x, r.y, r.width, r.height));
    if (moved) {
        parked_ledger_forget_window(daemon, node->window_id, false);
    }
    return moved;
}

static bool apply_visible_walk(Daemon *daemon, Node *node,
                               uint32_t fs_window_id, TreeRect fs_rect,
                               uint32_t skip_window_id)
{
    if (node == NULL) {
        return true;
    }
    if (!node_is_leaf(node)) {
        bool first_ok = apply_visible_walk(daemon, node->first_child,
                                           fs_window_id, fs_rect,
                                           skip_window_id);
        bool second_ok = apply_visible_walk(daemon, node->second_child,
                                            fs_window_id, fs_rect,
                                            skip_window_id);
        return first_ok && second_ok;
    }
    if (skip_window_id != 0 && node->window_id == skip_window_id) {
        return true;
    }
    return apply_visible_leaf(daemon, node, fs_window_id, fs_rect);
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

bool apply_desktop_frames(Daemon *daemon, int desktop_index, bool active)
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
        uint32_t priority_wid = desktop->focused_window_id;
        bool priority_ok = true;
        if (priority_wid != 0) {
            Node *priority_node =
                tree_find_window(&desktop->tree, priority_wid);
            if (priority_node != NULL && node_is_leaf(priority_node)) {
                priority_ok = apply_visible_leaf(daemon, priority_node, fs_id,
                                                 fs_rect);
            } else {
                priority_wid = 0;
            }
        }
        bool rest_ok = apply_visible_walk(daemon, desktop->tree.root, fs_id,
                                          fs_rect, priority_wid);
        ok = priority_ok && rest_ok;
    } else {
        ok = apply_hidden_walk(daemon, desktop->tree.root);
    }
    ax_batch_end();
    daemon->is_applying_layout = previous;
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    daemon->ignore_layout_events_until = now + LAYOUT_EVENT_COOLDOWN_SEC;
    daemon->self_apply_guard_until = now + SELF_APPLY_GUARD_SEC;
    parked_ledger_flush(daemon);
    if (!ok) {
        request_retry_layout(daemon, RETRY_SYNC_DELAY_SEC);
    }
    return ok;
}

void update_active_desktop(Daemon *daemon)
{
    (void)apply_desktop_frames(daemon, daemon->active_desktop, true);
}

static bool node_has_min_size_overflow(Daemon *d, const Node *node)
{
    if (node == NULL) {
        return false;
    }
    if (!node_is_leaf(node)) {
        bool first = node_has_min_size_overflow(d, node->first_child);
        bool second = node_has_min_size_overflow(d, node->second_child);
        return first || second;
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
    double ax_w = 0.0;
    double ax_h = 0.0;
    if (!ax_get_window_size_live((AXUIElementRef)node->ax_ref,
                                 &ax_w, &ax_h)) {
        return false;
    }
    bool w_over = ax_w > node->rect.width + MIN_SIZE_OVERFLOW_PX;
    bool h_over = ax_h > node->rect.height + MIN_SIZE_OVERFLOW_PX;
    if (tracked != NULL) {
        if (w_over) {
            tracked->learned_min_w = ax_w;
        } else if (tracked->learned_min_w > 0.0 &&
                   ax_w < tracked->learned_min_w - 4.0) {
            tracked->learned_min_w = 0.0;
        }
        if (h_over) {
            tracked->learned_min_h = ax_h;
        } else if (tracked->learned_min_h > 0.0 &&
                   ax_h < tracked->learned_min_h - 4.0) {
            tracked->learned_min_h = 0.0;
        }
    }
    return w_over || h_over;
}

bool active_desktop_has_min_size_overflow(Daemon *d)
{
    if (d == NULL) {
        return false;
    }
    return node_has_min_size_overflow(
        d, d->desktops[d->active_desktop].tree.root);
}

static bool node_violates_learned_min_size(Daemon *d, const Node *node)
{
    if (node == NULL) {
        return false;
    }
    if (!node_is_leaf(node)) {
        return node_violates_learned_min_size(d, node->first_child) ||
               node_violates_learned_min_size(d, node->second_child);
    }
    if (node->floating || node->hidden || node->ax_ref == NULL) {
        return false;
    }
    TrackedWindow *tracked = tracked_get(d, node->window_id);
    if (tracked == NULL || tracked->is_hidden) {
        return false;
    }
    if (tracked->learned_min_w <= 0.0 && tracked->learned_min_h <= 0.0) {
        return false;
    }
    bool shrinking_w = tracked->last_applied_w <= 0.0 ||
                       node->rect.width < tracked->last_applied_w - 0.5;
    bool shrinking_h = tracked->last_applied_h <= 0.0 ||
                       node->rect.height < tracked->last_applied_h - 0.5;
    if (shrinking_w && tracked->learned_min_w > 0.0 &&
        node->rect.width + MIN_SIZE_OVERFLOW_PX < tracked->learned_min_w) {
        return true;
    }
    if (shrinking_h && tracked->learned_min_h > 0.0 &&
        node->rect.height + MIN_SIZE_OVERFLOW_PX < tracked->learned_min_h) {
        return true;
    }
    return false;
}

bool active_desktop_violates_learned_min_size(Daemon *d)
{
    if (d == NULL) {
        return false;
    }
    Desktop *desktop = &d->desktops[d->active_desktop];
    layout_tree_preserve(d, &desktop->tree);
    return node_violates_learned_min_size(d, desktop->tree.root);
}

void relayout_desktop_tree(Daemon *daemon, int desktop_index)
{
    if (daemon == NULL || desktop_index < 0 || desktop_index >= DESKTOP_COUNT) {
        return;
    }
    layout_tree_preserve(daemon, &daemon->desktops[desktop_index].tree);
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

Node *find_node_by_ax_element(Daemon *daemon, AXUIElementRef element,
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

bool node_is_visible_window(Daemon *daemon, Node *node)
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

bool active_desktop_has_visible_window(Daemon *daemon)
{
    if (daemon == NULL) {
        return false;
    }
    return active_desktop_has_visible_walk(
        daemon, daemon->desktops[daemon->active_desktop].tree.root);
}

pid_t node_pid(Daemon *daemon, Node *node)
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

void update_focus_from_element(Daemon *daemon, AXUIElementRef element,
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
    bool focused_unmanaged_onscreen = false;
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
            AXUIElementRef focused_win = (AXUIElementRef)focused_ref;
            for (int i = 0; i < DESKTOP_COUNT; i++) {
                Node *node = node_by_ax_element_walk(daemon->desktops[i].tree.root,
                                                     focused_win, NULL, i);
                if (node != NULL) {
                    found = node;
                    found_desktop = i;
                    break;
                }
            }
            if (found == NULL) {
                bool is_scratchpad =
                    scratchpad_find_by_ax(daemon, focused_win) >= 0;
                uint32_t focused_wid = 0;
                if (!is_scratchpad &&
                    ax_get_window_id(focused_win, &focused_wid) &&
                    scratchpad_find_by_window_id(daemon, focused_wid) >= 0) {
                    is_scratchpad = true;
                }
                double fx = 0.0, fy = 0.0, fw = 0.0, fh = 0.0;
                if (!is_scratchpad &&
                    !ax_window_is_minimized(focused_win) &&
                    ax_get_window_frame(focused_win, &fx, &fy, &fw, &fh) &&
                    fw > 0.0 && fh > 0.0 &&
                    !ax_is_frame_offscreen(&daemon->park_cfg, fx, fy, fw, fh,
                                           AX_PARK_SLIVER_PX)) {
                    focused_unmanaged_onscreen = true;
                }
            }
        }
        if (focused_ref != NULL) {
            CFRelease(focused_ref);
        }
    }

    if (found == NULL && is_app_activation && event_pid > 0 &&
        !focused_unmanaged_onscreen) {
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
            ax_is_frame_offscreen(&daemon->park_cfg, wx, wy, ww, wh,
                                  AX_PARK_SLIVER_PX);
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

void collect_leaf_ids_walk(const Node *node, WindowIdList *list)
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

typedef struct {
    pid_t pids[64];
    bool hidden[64];
    size_t count;
} PidHiddenCache;

static bool pid_hidden_cached(PidHiddenCache *cache, pid_t pid)
{
    if (pid <= 0) {
        return false;
    }
    for (size_t i = 0; i < cache->count; i++) {
        if (cache->pids[i] == pid) {
            return cache->hidden[i];
        }
    }
    bool hidden = ax_pid_is_hidden(pid);
    if (cache->count < 64) {
        cache->pids[cache->count] = pid;
        cache->hidden[cache->count] = hidden;
        cache->count++;
    }
    return hidden;
}

static bool layout_process_alive(pid_t pid)
{
    if (pid <= 0) {
        return false;
    }
    uint64_t sec = 0;
    uint64_t usec = 0;
    return ax_get_process_start_time(pid, &sec, &usec);
}

static bool limbo_entry_matches_live(const LimboEntry *entry, pid_t live_pid)
{
    if (entry == NULL || entry->pid <= 0 || live_pid <= 0 ||
        entry->pid != live_pid) {
        return false;
    }
    uint64_t sec = 0;
    uint64_t usec = 0;
    if (!ax_get_process_start_time(live_pid, &sec, &usec)) {
        return false;
    }
    if (entry->proc_start_sec != 0 || entry->proc_start_usec != 0) {
        if (sec != entry->proc_start_sec || usec != entry->proc_start_usec) {
            return false;
        }
    }
    return true;
}

static void limbo_prune_dead(Daemon *daemon)
{
    if (daemon->limbo.count == 0) {
        return;
    }
    size_t kept = 0;
    bool forgot = false;
    for (size_t i = 0; i < daemon->limbo.count; i++) {
        LimboEntry entry = daemon->limbo.entries[i];
        bool alive = false;
        if (entry.pid > 0) {
            uint64_t sec = 0;
            uint64_t usec = 0;
            if (ax_get_process_start_time(entry.pid, &sec, &usec)) {
                if (entry.proc_start_sec == 0 && entry.proc_start_usec == 0) {
                    alive = true;
                } else {
                    alive = sec == entry.proc_start_sec &&
                            usec == entry.proc_start_usec;
                }
            }
        }
        if (alive) {
            if (kept != i) {
                daemon->limbo.entries[kept] = entry;
            }
            kept++;
        } else {
            parked_ledger_forget_window(daemon, entry.window_id, false);
            forgot = true;
        }
    }
    daemon->limbo.count = kept;
    if (forgot) {
        parked_ledger_flush(daemon);
    }
}

static bool limbo_enter_node(Daemon *daemon, int desktop_index, Node *node,
                             pid_t pid, LimboReason reason)
{
    if (node == NULL || node->window_id == 0) {
        return false;
    }
    LimboEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.window_id = node->window_id;
    entry.pid = pid;
    if (pid > 0) {
        (void)ax_get_process_start_time(pid, &entry.proc_start_sec,
                                        &entry.proc_start_usec);
    }
    entry.desktop_index = desktop_index;
    entry.floating = node->floating;
    TrackedWindow *tracked = tracked_get(daemon, node->window_id);
    entry.was_hidden = node->hidden ||
                       (tracked != NULL && tracked->is_hidden);
    if (tracked != NULL && tracked->has_saved_frame &&
        tracked->saved_frame.width > 0.0 &&
        tracked->saved_frame.height > 0.0) {
        entry.has_saved_frame = true;
        entry.saved_frame = (ParkRect){tracked->saved_frame.x,
                                       tracked->saved_frame.y,
                                       tracked->saved_frame.width,
                                       tracked->saved_frame.height};
    } else if (node->rect.width > 0.0 && node->rect.height > 0.0) {
        entry.has_saved_frame = true;
        entry.saved_frame = (ParkRect){node->rect.x, node->rect.y,
                                       node->rect.width, node->rect.height};
    }
    entry.scratchpad_slot = -1;
    entry.reason = reason;
    entry.entered_at = CFAbsoluteTimeGetCurrent();
    return limbo_upsert(&daemon->limbo, &entry);
}

static void limbo_mirror_scratchpad(Daemon *daemon, int slot,
                                    LimboReason reason, pid_t pid)
{
    if (slot < 0 || slot >= SCRATCHPAD_SLOTS) {
        return;
    }
    ScratchpadSlot *sp = &daemon->scratchpads[slot];
    if (sp->window_id == 0) {
        return;
    }
    LimboEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.window_id = sp->window_id;
    entry.pid = pid > 0 ? pid : sp->pid;
    if (entry.pid > 0) {
        (void)ax_get_process_start_time(entry.pid, &entry.proc_start_sec,
                                        &entry.proc_start_usec);
    }
    entry.desktop_index = daemon->active_desktop;
    if (entry.desktop_index < 0 || entry.desktop_index >= DESKTOP_COUNT) {
        entry.desktop_index = 0;
    }
    entry.floating = true;
    entry.was_hidden = !sp->visible;
    if (sp->has_frame && sp->frame.width > 0.0 && sp->frame.height > 0.0) {
        entry.has_saved_frame = true;
        entry.saved_frame = (ParkRect){sp->frame.x, sp->frame.y,
                                       sp->frame.width, sp->frame.height};
    }
    entry.scratchpad_slot = slot;
    entry.reason = reason;
    entry.entered_at = CFAbsoluteTimeGetCurrent();
    if (limbo_upsert(&daemon->limbo, &entry)) {
        scratchpad_clear_slot(daemon, slot);
    }
}

bool sync_windows(Daemon *daemon, bool initial)
{
    if (daemon->syncing || daemon->is_applying_layout) {
        return false;
    }
    if (daemon_display_unavailable(daemon)) {
        return false;
    }
    daemon->syncing = true;
    daemon->last_sync_changed = false;

    uint32_t live_ids[MAX_LIVE_WINDOWS];
    size_t live_count = 0;
    bool live_ok = ax_collect_all_window_ids(live_ids, MAX_LIVE_WINDOWS, &live_count);
    bool need_retry = false;
    bool need_layout_retry = false;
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

    PidHiddenCache hidden_cache;
    memset(&hidden_cache, 0, sizeof(hidden_cache));
    CFAbsoluteTime limbo_now = CFAbsoluteTimeGetCurrent();
    (void)limbo_prune_expired(&daemon->limbo, limbo_now,
                              LIMBO_TRANSIENT_TTL_SEC);
    limbo_prune_dead(daemon);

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
        pid_t pid = sp->pid;
        if (match != NULL && match->element != NULL) {
            if (ax_ref == NULL || !CFEqual(ax_ref, match->element)) {
                if (sp->ax_ref != NULL) {
                    CFRelease(sp->ax_ref);
                }
                sp->ax_ref = (AXUIElementRef)CFRetain(match->element);
                ax_ref = sp->ax_ref;
            }
            pid = match->pid > 0 ? match->pid : pid;
            sp->pid = pid;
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
            if (pid <= 0 && ax_ref != NULL &&
                AXUIElementGetPid(ax_ref, &pid) != kAXErrorSuccess) {
                pid = 0;
            }
        }
        app_hidden = pid_hidden_cached(&hidden_cache, pid);
        if (in_wake_grace) {
            if (!valid || (!in_live && !alive)) {
                need_retry = true;
            }
            continue;
        }
        if (fullscreen) {
            parked_ledger_forget_window(daemon, sp->window_id, true);
            limbo_remove(&daemon->limbo, sp->window_id);
            scratchpad_clear_slot(daemon, s);
            continue;
        }
        if (minimized || app_hidden) {
            LimboReason reason = app_hidden ? LIMBO_APP_HIDDEN
                                            : LIMBO_MINIMIZED;
            if (valid && ax_ref != NULL) {
                scratchpad_fsm_suspend(&sp->op_state, &sp->retry_count,
                                       &sp->suspended);
                sp->suspended = true;
                continue;
            }
            if (pid > 0 && layout_process_alive(pid)) {
                limbo_mirror_scratchpad(daemon, s, reason, pid);
            } else if (!in_live && !alive) {
                parked_ledger_forget_window(daemon, sp->window_id, true);
                limbo_remove(&daemon->limbo, sp->window_id);
                scratchpad_clear_slot(daemon, s);
            } else if (pid > 0) {
                limbo_mirror_scratchpad(daemon, s, reason, pid);
            } else {
                parked_ledger_forget_window(daemon, sp->window_id, true);
                limbo_remove(&daemon->limbo, sp->window_id);
                scratchpad_clear_slot(daemon, s);
            }
            continue;
        }
        if (!valid) {
            if (pid > 0 && layout_process_alive(pid)) {
                LimboReason reason =
                    ax_pid_is_throttled_status(pid) ? LIMBO_THROTTLED
                                                    : LIMBO_TRANSIENT;
                limbo_mirror_scratchpad(daemon, s, reason, pid);
                need_retry = true;
            } else {
                parked_ledger_forget_window(daemon, sp->window_id, true);
                limbo_remove(&daemon->limbo, sp->window_id);
                scratchpad_clear_slot(daemon, s);
            }
            continue;
        }
        if (!in_live && !alive) {
            if (pid > 0 && layout_process_alive(pid)) {
                LimboReason reason =
                    ax_pid_is_throttled_status(pid) ? LIMBO_THROTTLED
                                                    : LIMBO_TRANSIENT;
                limbo_mirror_scratchpad(daemon, s, reason, pid);
                need_retry = true;
            } else {
                parked_ledger_forget_window(daemon, sp->window_id, true);
                limbo_remove(&daemon->limbo, sp->window_id);
                scratchpad_clear_slot(daemon, s);
            }
            continue;
        }
        if (sp->suspended) {
            scratchpad_fsm_resume(&sp->op_state, &sp->retry_count,
                                  &sp->suspended);
            sp->suspended = false;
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
        pid_t pid = 0;
        if (!tracked_get_pid(daemon, window_id, &pid)) {
            pid = 0;
        }

        if (match != NULL && match->element != NULL) {
            if (ax_ref == NULL || !CFEqual(ax_ref, match->element)) {
                if (rebind_node_ax_ref(daemon, node, match->element,
                                       match->pid)) {
                    ax_ref = (AXUIElementRef)node->ax_ref;
                    changed = true;
                }
            }
            if (match->pid > 0) {
                pid = match->pid;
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
            if (pid <= 0 && ax_ref != NULL &&
                AXUIElementGetPid(ax_ref, &pid) != kAXErrorSuccess) {
                pid = 0;
            }
        }
        app_hidden = pid_hidden_cached(&hidden_cache, pid);

        if (in_wake_grace) {
            if (!valid || (!in_live && !alive)) {
                need_retry = true;
            }
            continue;
        }
        bool remove_node = false;
        bool record_destroy = false;
        bool confirmed_destroy = false;
        bool enter_limbo = false;
        LimboReason limbo_reason = LIMBO_TRANSIENT;
        if (minimized || app_hidden) {
            remove_node = true;
            limbo_reason = app_hidden ? LIMBO_APP_HIDDEN : LIMBO_MINIMIZED;
            if (pid > 0 && layout_process_alive(pid)) {
                enter_limbo = true;
            } else if (pid > 0) {
                record_destroy = true;
                confirmed_destroy = true;
            }
        } else if (!valid) {
            remove_node = true;
            need_retry = true;
            if (pid > 0 && layout_process_alive(pid)) {
                enter_limbo = true;
                limbo_reason = ax_pid_is_throttled_status(pid)
                                   ? LIMBO_THROTTLED
                                   : LIMBO_TRANSIENT;
            } else if (pid > 0) {
                record_destroy = true;
                confirmed_destroy = true;
            } else {
                record_destroy = true;
                confirmed_destroy = true;
            }
        } else if (fullscreen) {
            remove_node = true;
            record_destroy = true;
            confirmed_destroy = true;
        } else if (!in_live && !alive) {
            remove_node = true;
            if (pid > 0 && layout_process_alive(pid)) {
                enter_limbo = true;
                need_retry = true;
                limbo_reason = ax_pid_is_throttled_status(pid)
                                   ? LIMBO_THROTTLED
                                   : LIMBO_TRANSIENT;
            } else {
                record_destroy = true;
                confirmed_destroy = true;
            }
        }
        if (!remove_node) {
            continue;
        }
        if (desktop_index == daemon->active_desktop &&
            daemon->desktops[desktop_index].focused_window_id == window_id) {
            removed_active_focus = true;
        }
        if (enter_limbo) {
            (void)limbo_enter_node(daemon, desktop_index, node, pid,
                                   limbo_reason);
        } else if (confirmed_destroy) {
            limbo_remove(&daemon->limbo, window_id);
        }
        if (record_destroy) {
            pid_t destroyed_pid = 0;
            if (!tracked_get_pid(daemon, window_id, &destroyed_pid) &&
                ax_ref != NULL &&
                AXUIElementGetPid(ax_ref, &destroyed_pid) != kAXErrorSuccess) {
                destroyed_pid = 0;
            }
            record_window_destroyed(daemon, destroyed_pid);
            parked_ledger_forget_window(daemon, window_id, true);
        }
        remove_window_node(daemon, desktop_index, node);
        changed = true;
    }
    free(existing.items);

    if (live_ok) {
        ignored_cache_prune(daemon, live_ids, live_count);
    }

    uint32_t last_added_id = 0;
    size_t newly_claimed = 0;
    RestoreOrderEntry *restore_order = NULL;
    size_t restore_count = 0;
    if (list_ok) {
        if (restore_fsm_is_claiming(&daemon->restore_fsm) && list.count > 0) {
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
                    for (size_t s = 0; s < state_saved_window_count(); s++) {
                        SavedWindow *saved = state_saved_window_at(s);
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
                    for (size_t s = 0; s < state_saved_window_count(); s++) {
                        SavedWindow *saved = state_saved_window_at(s);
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
                    for (size_t s = 0; s < state_saved_window_count(); s++) {
                        SavedWindow *saved = state_saved_window_at(s);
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
                    for (size_t s = 0; s < state_saved_window_count(); s++) {
                        SavedWindow *saved = state_saved_window_at(s);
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

            bool have_limbo = false;
            LimboEntry limbo_entry;
            memset(&limbo_entry, 0, sizeof(limbo_entry));
            if (limbo_find(&daemon->limbo, window_id) != NULL) {
                pid_t live_pid = list.windows[i].pid;
                if (pid_hidden_cached(&hidden_cache, live_pid) ||
                    ax_window_is_minimized(list.windows[i].element)) {
                    continue;
                }
                if (limbo_take(&daemon->limbo, window_id, &limbo_entry) &&
                    limbo_entry_matches_live(&limbo_entry, live_pid)) {
                    if (limbo_entry.scratchpad_slot >= 0 &&
                        limbo_entry.scratchpad_slot < SCRATCHPAD_SLOTS) {
                        int slot = limbo_entry.scratchpad_slot;
                        ScratchpadSlot *sp = &daemon->scratchpads[slot];
                        if ((sp->window_id == 0 ||
                             sp->window_id == window_id) &&
                            scratchpad_reattach_from_limbo(
                                daemon, slot, &limbo_entry, live_pid,
                                list.windows[i].element)) {
                            changed = true;
                            continue;
                        }
                    }
                    have_limbo = true;
                }
            }

            RuleState rule_state = RULE_STATE_NONE;
            int rule_desktop = -1;
            bool floating = have_limbo ? limbo_entry.floating : false;
            if (!have_limbo) {
                resolve_window_rule(daemon, list.windows[i].pid,
                                    list.windows[i].element, &rule_state,
                                    &rule_desktop);
                if (rule_state == RULE_STATE_IGNORE) {
                    if (!ignored_cache_add(daemon, window_id)) {
                        need_retry = true;
                    }
                    continue;
                }
                if (rule_state == RULE_STATE_FLOATING) {
                    floating = true;
                } else if (rule_state == RULE_STATE_TILED) {
                    floating = false;
                } else if (rule_state == RULE_STATE_NONE) {
                    AxWindowKind kind =
                        ax_classify_window(list.windows[i].element);
                    if (kind == AX_WIN_INVALID || kind == AX_WIN_UNKNOWN) {
                        need_retry = true;
                        if (daemon->retry_sync_attempts <= 1 &&
                            retry_delay > FAST_RETRY_SYNC_DELAY_SEC) {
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
            }

            int target_index;
            if (have_limbo) {
                target_index = limbo_entry.desktop_index;
                if (target_index < 0 || target_index >= DESKTOP_COUNT) {
                    target_index = daemon->active_desktop;
                }
            } else {
                target_index = rule_desktop >= 0 ? rule_desktop
                                                 : daemon->active_desktop;
                if (target_index < 0 || target_index >= DESKTOP_COUNT) {
                    target_index = daemon->active_desktop;
                }
            }

            bool have_saved = false;
            bool claimed_saved = false;
            bool saved_has_frame = false;
            double saved_weight = 1.0;
            TreeRect saved_frame = {0.0, 0.0, 0.0, 0.0};
            char cached_app_id[128] = {0};
            char cached_title[256] = {0};
            bool have_cached_app_id = false;
            bool have_cached_title = false;
            if (have_limbo) {
                have_saved = true;
                saved_has_frame = limbo_entry.has_saved_frame;
                saved_weight = 1.0;
                if (limbo_entry.has_saved_frame) {
                    saved_frame = (TreeRect){limbo_entry.saved_frame.x,
                                             limbo_entry.saved_frame.y,
                                             limbo_entry.saved_frame.width,
                                             limbo_entry.saved_frame.height};
                }
            } else if (restore_fsm_is_claiming(&daemon->restore_fsm)) {
                SavedWindow *saved = NULL;
                if (restore_order != NULL) {
                    if (restore_order[order_idx].eligible) {
                        size_t aid_len = strlen(restore_order[order_idx].app_id);
                        if (aid_len >= sizeof(cached_app_id)) {
                            aid_len = sizeof(cached_app_id) - 1;
                        }
                        memcpy(cached_app_id, restore_order[order_idx].app_id, aid_len);
                        cached_app_id[aid_len] = '\0';
                        size_t ttl_len = strlen(restore_order[order_idx].title);
                        if (ttl_len >= sizeof(cached_title)) {
                            ttl_len = sizeof(cached_title) - 1;
                        }
                        memcpy(cached_title, restore_order[order_idx].title, ttl_len);
                        cached_title[ttl_len] = '\0';
                        have_cached_app_id = true;
                        have_cached_title = true;
                    }
                    if (restore_order[order_idx].has_saved) {
                        saved = state_saved_window_at(restore_order[order_idx].saved_index);
                    }
                } else {
                    (void)ax_get_window_title(list.windows[i].element,
                                              cached_title, sizeof(cached_title));
                    resolve_app_id(list.windows[i].pid, cached_app_id,
                                   sizeof(cached_app_id));
                    have_cached_app_id = true;
                    have_cached_title = true;
                    saved = find_saved_window(list.windows[i].pid,
                                              cached_app_id, cached_title);
                }
                if (saved != NULL) {
                    saved->used = true;
                    have_saved = true;
                    claimed_saved = true;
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
                        ax_is_frame_offscreen(&daemon->park_cfg, rx, ry,
                                              rw, rh, AX_PARK_SLIVER_PX)) {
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
            if (claimed_saved) {
                newly_claimed++;
            }
            observe_window(daemon, window_id, list.windows[i].pid,
                           list.windows[i].element);
            TrackedWindow *tracked = tracked_get(daemon, window_id);
            if (tracked != NULL) {
                if (!have_cached_app_id) {
                    if (!tracked_copy_app_id_for_pid(daemon, list.windows[i].pid,
                                                     cached_app_id,
                                                     sizeof(cached_app_id))) {
                        resolve_app_id(list.windows[i].pid, cached_app_id,
                                       sizeof(cached_app_id));
                    }
                }
                if (!have_cached_title) {
                    (void)ax_get_window_title(list.windows[i].element,
                                              cached_title, sizeof(cached_title));
                }
                if (cached_app_id[0] != '\0') {
                    size_t aid_len = strlen(cached_app_id);
                    if (aid_len >= sizeof(tracked->app_id)) {
                        aid_len = sizeof(tracked->app_id) - 1;
                    }
                    memcpy(tracked->app_id, cached_app_id, aid_len);
                    tracked->app_id[aid_len] = '\0';
                    tracked->has_cached_app_id = true;
                }
                size_t ttl_len = strlen(cached_title);
                if (ttl_len >= sizeof(tracked->title)) {
                    ttl_len = sizeof(tracked->title) - 1;
                }
                memcpy(tracked->title, cached_title, ttl_len);
                tracked->title[ttl_len] = '\0';
                tracked->has_cached_title = true;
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
                if (have_limbo) {
                    if (limbo_entry.has_saved_frame) {
                        tracked->saved_frame = saved_frame;
                        tracked->has_saved_frame = true;
                    }
                    tracked->is_hidden =
                        limbo_entry.was_hidden ||
                        target_index != daemon->active_desktop;
                }
            }
            desktop_set_focus(desktop, window_id);
            if (target_index != daemon->active_desktop) {
                if (!move_node_hidden(daemon, leaf)) {
                    need_retry = true;
                    need_layout_retry = true;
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
    daemon->last_sync_changed = changed;
    if (need_retry) {
        if (need_layout_retry) {
            request_retry_layout(daemon, retry_delay);
        } else {
            request_retry_sync(daemon, retry_delay);
        }
    } else if (!daemon->in_retry_sync &&
               daemon->retry_sync_timer == NULL) {
        daemon->retry_needed = false;
        daemon->retry_layout_needed = false;
        daemon->retry_sync_attempts = 0;
    }
    if (restore_fsm_is_claiming(&daemon->restore_fsm)) {
        double restore_now = CFAbsoluteTimeGetCurrent();
        bool phase_changed = restore_fsm_on_sync(
            &daemon->restore_fsm, newly_claimed, list_ok, restore_now);
        daemon->restoring_state =
            restore_fsm_is_claiming(&daemon->restore_fsm);
        if (phase_changed || !restore_fsm_is_active(&daemon->restore_fsm)) {
            restore_on_transition_done(daemon);
        } else {
            restore_schedule_timer(daemon);
        }
    }
    scratchpad_process_pending(daemon);
    return true;
}

bool sync_created_window(Daemon *daemon, AXUIElementRef element)
{
    if (daemon == NULL || element == NULL || daemon->syncing ||
        daemon->is_applying_layout || daemon_display_unavailable(daemon)) {
        return false;
    }
    pid_t pid = 0;
    if (AXUIElementGetPid(element, &pid) != kAXErrorSuccess || pid <= 0) {
        return false;
    }
    uint32_t window_id = 0;
    if (!ax_get_window_id(element, &window_id) || window_id == 0) {
        return false;
    }
    if (find_node_anywhere(daemon, window_id, NULL) != NULL ||
        find_node_by_ax_element(daemon, element, NULL) != NULL ||
        scratchpad_find_by_window_id(daemon, window_id) >= 0 ||
        scratchpad_find_by_ax(daemon, element) >= 0 ||
        ignored_cache_contains(daemon, window_id)) {
        return true;
    }

    CGRect frame = CGRectZero;
    if (!ax_window_is_manageable_element(element, &frame)) {
        AxWindowKind probe_kind = ax_classify_window(element);
        if (probe_kind == AX_WIN_DIALOG_OR_POPUP) {
            (void)ignored_cache_add(daemon, window_id);
        } else {
            request_retry_sync(daemon, FAST_RETRY_SYNC_DELAY_SEC);
        }
        return true;
    }

    RuleState rule_state = RULE_STATE_NONE;
    int rule_desktop = -1;
    resolve_window_rule(daemon, pid, element, &rule_state, &rule_desktop);
    if (rule_state == RULE_STATE_IGNORE) {
        (void)ignored_cache_add(daemon, window_id);
        return true;
    }

    bool floating = false;
    if (rule_state == RULE_STATE_FLOATING) {
        floating = true;
    } else if (rule_state == RULE_STATE_TILED) {
        floating = false;
    } else {
        AxWindowKind kind = ax_classify_window(element);
        if (kind == AX_WIN_INVALID || kind == AX_WIN_UNKNOWN) {
            request_retry_sync(daemon, FAST_RETRY_SYNC_DELAY_SEC);
            return true;
        }
        if (kind == AX_WIN_DIALOG_OR_POPUP) {
            (void)ignored_cache_add(daemon, window_id);
            return true;
        }
        floating = (kind == AX_WIN_NON_RESIZABLE);
    }

    int target_index = rule_desktop >= 0 ? rule_desktop : daemon->active_desktop;
    if (target_index < 0 || target_index >= DESKTOP_COUNT) {
        target_index = daemon->active_desktop;
    }
    Desktop *desktop = &daemon->desktops[target_index];

    TreeRect float_rect = {frame.origin.x, frame.origin.y,
                           frame.size.width, frame.size.height};
    bool have_float_rect =
        floating && frame.size.width > 0.0 && frame.size.height > 0.0;

    Node *target = desktop_insert_target(desktop);
    Node *leaf = insert_window(daemon, desktop, target, window_id, element,
                               floating, have_float_rect ? &float_rect : NULL);
    if (leaf == NULL) {
        request_retry_sync(daemon, FAST_RETRY_SYNC_DELAY_SEC);
        return true;
    }
    observe_window(daemon, window_id, pid, element);

    TrackedWindow *tracked = tracked_get(daemon, window_id);
    if (tracked != NULL) {
        char cached_app_id[128] = {0};
        if (!tracked_copy_app_id_for_pid(daemon, pid, cached_app_id,
                                         sizeof(cached_app_id))) {
            resolve_app_id(pid, cached_app_id, sizeof(cached_app_id));
        }
        if (cached_app_id[0] != '\0') {
            size_t aid_len = strlen(cached_app_id);
            if (aid_len >= sizeof(tracked->app_id)) {
                aid_len = sizeof(tracked->app_id) - 1;
            }
            memcpy(tracked->app_id, cached_app_id, aid_len);
            tracked->app_id[aid_len] = '\0';
            tracked->has_cached_app_id = true;
        }
        char cached_title[256] = {0};
        (void)ax_get_window_title(element, cached_title, sizeof(cached_title));
        size_t ttl_len = strlen(cached_title);
        if (ttl_len >= sizeof(tracked->title)) {
            ttl_len = sizeof(tracked->title) - 1;
        }
        memcpy(tracked->title, cached_title, ttl_len);
        tracked->title[ttl_len] = '\0';
        tracked->has_cached_title = true;
        if (floating && have_float_rect) {
            tracked->saved_frame = float_rect;
            tracked->has_saved_frame = true;
        }
        tracked->is_hidden = false;
    }

    desktop_set_focus(desktop, window_id);
    if (target_index != daemon->active_desktop) {
        if (!move_node_hidden(daemon, leaf)) {
            request_retry_layout(daemon, FAST_RETRY_SYNC_DELAY_SEC);
        }
    } else {
        update_active_desktop(daemon);
        if (leaf->ax_ref != NULL) {
            focus_window(daemon, (AXUIElementRef)leaf->ax_ref);
        }
    }
    broadcast_status(daemon);
    state_save(daemon);
    return true;
}

bool resolve_target_node(Daemon *daemon, Desktop *desktop, Node *current,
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

void reconfigure_displays(Daemon *daemon)
{
    cancel_display_reconfig_timer(daemon);
    cancel_switch_timer(daemon);
    cancel_resize_timer(daemon);
    cancel_move_timer(daemon);
    cancel_retry_sync_timer(daemon);
    cancel_focus_guard_timers(daemon);
    ax_invalidate_park_cache();
    daemon->retry_sync_attempts = 0;
    daemon->retry_needed = false;
    daemon->retry_layout_needed = false;
    daemon->ffm_has_last_pos = false;
    update_screen_bounds(daemon);
    apply_effective_top_padding(daemon);
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        daemon->desktops[i].tree.bounds = daemon->work_rect;
    }
    restore_on_display_available(daemon);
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

void cancel_switch_timer(Daemon *d)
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

void flush_pending_desktop_switch(Daemon *d)
{
    if (d == NULL) {
        return;
    }
    cancel_switch_timer(d);
    if (d->active_desktop != d->applied_desktop) {
        apply_desktop_transition(d);
    }
}

void switch_desktop(Daemon *daemon, int target)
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
        request_retry_layout(daemon, RETRY_SYNC_DELAY_SEC);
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
    double tx = 0.0;
    double ty = 0.0;
    (void)node_park_point(daemon, node, &tx, &ty);
    if (ax_get_window_frame(ax_ref, &wx, &wy, &ww, &wh) &&
        ax_is_frame_offscreen(&daemon->park_cfg, wx, wy, ww, wh,
                              AX_PARK_SLIVER_PX) &&
        fabs(wx - tx) <= 8.0 && fabs(wy - ty) <= 8.0) {
        node->hidden = true;
        if (tracked != NULL) {
            tracked->is_hidden = true;
        }
        return true;
    }
    return move_node_hidden(daemon, node);
}

bool repark_hidden_windows(Daemon *daemon)
{
    bool ok = true;
    ax_batch_begin();
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        if (!repark_hidden_walk(daemon, daemon->desktops[i].tree.root)) {
            ok = false;
        }
    }
    for (int s = 0; s < SCRATCHPAD_SLOTS; s++) {
        ScratchpadSlot *sp = &daemon->scratchpads[s];
        if (sp->window_id != 0 && !sp->visible && !sp->suspended) {
            if (!scratchpad_park_slot(daemon, s) &&
                !sp->suspended &&
                sp->op_state != SP_OP_IDLE) {
                ok = false;
            }
        }
    }
    ax_batch_end();
    if (!ok) {
        request_retry_layout(daemon, RETRY_SYNC_DELAY_SEC);
    }
    return ok;
}

bool repark_inactive_desktop_walk(Daemon *daemon, Node *node)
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
        request_retry_layout(daemon, RETRY_SYNC_DELAY_SEC);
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
    double tx = 0.0;
    double ty = 0.0;
    (void)node_park_point(daemon, node, &tx, &ty);
    if (ax_get_window_frame(ax_ref, &wx, &wy, &ww, &wh) &&
        ax_is_frame_offscreen(&daemon->park_cfg, wx, wy, ww, wh,
                              AX_PARK_SLIVER_PX) &&
        fabs(wx - tx) <= 8.0 && fabs(wy - ty) <= 8.0) {
        node->hidden = true;
        TrackedWindow *tracked = tracked_get(daemon, node->window_id);
        if (tracked != NULL) {
            tracked->is_hidden = true;
        }
        return true;
    }
    return move_node_hidden(daemon, node);
}

bool resize_focused_node(Daemon *daemon, Desktop *desktop, Node *leaf,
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

double master_stack_usable_height(const Tree *tree,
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

double master_stack_usable_width(const Tree *tree)
{
    double gap = tree->window_gap < 0.0 ? 0.0 : tree->window_gap;
    double inset_x = gap * 0.5;
    if (inset_x > tree->bounds.width * 0.5) {
        inset_x = tree->bounds.width * 0.5;
    }
    double usable_w = tree->bounds.width - 2.0 * inset_x;
    return usable_w > 0.0 ? usable_w : 0.0;
}

Node *select_vertical_resize_target(Daemon *daemon, Desktop *desktop)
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

void capture_ratio_snapshot(Node *root, RatioSnapshot *snapshot)
{
    snapshot->count = 0;
    capture_ratio_snapshot_walk(root, snapshot);
}

void restore_ratio_snapshot(const RatioSnapshot *snapshot)
{
    for (size_t i = 0; i < snapshot->count; i++) {
        if (snapshot->entries[i].node != NULL) {
            snapshot->entries[i].node->split_ratio =
                snapshot->entries[i].ratio;
        }
    }
}

void cancel_resize_timer(Daemon *d)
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

void cancel_move_timer(Daemon *d)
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

void handle_window_moved(Daemon *daemon, AXUIElementRef element)
{
    if (daemon == NULL || element == NULL || daemon->shutting_down ||
        restore_fsm_is_claiming(&daemon->restore_fsm) ||
        daemon->is_applying_layout) {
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

    if (d->shutting_down ||
        restore_fsm_is_claiming(&d->restore_fsm) ||
        d->is_applying_layout) {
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

void handle_window_resized(Daemon *daemon, AXUIElementRef element)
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
    } else {
        state_save(d);
    }
    CFRelease(element);
}

bool move_focused_to_desktop(Daemon *daemon, int target_index)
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

void mark_node_floating(Daemon *daemon, Node *node)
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

void mark_node_tiled(Daemon *daemon, Node *node)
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

void enter_node_fullscreen(Daemon *daemon, Desktop *desktop, Node *node)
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

void exit_desktop_fullscreen(Daemon *daemon, Desktop *desktop)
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

void ensure_active_focus_after_change(Daemon *daemon,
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

bool apply_rule_to_existing_windows(Daemon *daemon, const WindowRule *rule)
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

bool reapply_rules_to_existing_windows(Daemon *daemon)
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

static bool validate_bspmrc_dir(const char *path, uid_t uid)
{
    struct stat st;
    return lstat(path, &st) == 0 &&
           S_ISDIR(st.st_mode) &&
           st.st_uid == uid &&
           (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}

static bool validate_bspmrc_path(char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) {
        return false;
    }
    out[0] = '\0';

    const char *home = getenv("HOME");
    if (home == NULL || home[0] != '/') {
        return false;
    }
    size_t home_len = strlen(home);
    while (home_len > 1 && home[home_len - 1] == '/') {
        home_len--;
    }
    if (home_len >= PATH_MAX) {
        return false;
    }
    const char *sep = (home_len == 1 && home[0] == '/') ? "" : "/";

    char config_dir[PATH_MAX];
    int written = snprintf(config_dir, sizeof(config_dir), "%.*s%s.config",
                           (int)home_len, home, sep);
    if (written <= 0 || (size_t)written >= sizeof(config_dir)) {
        return false;
    }
    uid_t uid = getuid();
    if (!validate_bspmrc_dir(config_dir, uid)) {
        return false;
    }

    char bspm_dir[PATH_MAX];
    written = snprintf(bspm_dir, sizeof(bspm_dir), "%s/bspm", config_dir);
    if (written <= 0 || (size_t)written >= sizeof(bspm_dir)) {
        return false;
    }
    if (!validate_bspmrc_dir(bspm_dir, uid)) {
        return false;
    }

    char script_path[PATH_MAX];
    written = snprintf(script_path, sizeof(script_path), "%s/bspmrc", bspm_dir);
    if (written <= 0 || (size_t)written >= sizeof(script_path)) {
        return false;
    }
    struct stat st;
    if (lstat(script_path, &st) != 0 ||
        !S_ISREG(st.st_mode) ||
        st.st_uid != uid ||
        (st.st_mode & S_IXUSR) == 0 ||
        (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        return false;
    }
    if ((size_t)written >= out_size) {
        return false;
    }
    memcpy(out, script_path, (size_t)written + 1);
    return true;
}

bool bspmrc_is_executable(void)
{
    char script_path[PATH_MAX];
    return validate_bspmrc_path(script_path, sizeof(script_path));
}

static void launch_bspmrc(void)
{
    char script_path[PATH_MAX];
    if (!validate_bspmrc_path(script_path, sizeof(script_path))) {
        return;
    }

    char *path_entry = NULL;
    char **child_env = NULL;
    size_t env_out = 0;
    posix_spawnattr_t attr;
    bool attr_init = false;
    posix_spawn_file_actions_t actions;
    bool actions_init = false;

    char exe_path[PATH_MAX];
    uint32_t size = (uint32_t)sizeof(exe_path);
    if (_NSGetExecutablePath(exe_path, &size) == 0) {
        exe_path[sizeof(exe_path) - 1] = '\0';
        char *slash = strrchr(exe_path, '/');
        if (slash != NULL) {
            if (slash == exe_path) {
                exe_path[1] = '\0';
            } else {
                *slash = '\0';
            }
            const char *dir = exe_path;
            if (dir[0] != '\0') {
                const char *old_path = getenv("PATH");
                size_t dir_len = strlen(dir);
                size_t old_len = (old_path != NULL && old_path[0] != '\0')
                                     ? strlen(old_path)
                                     : 0;
                if (dir_len > SIZE_MAX - 7 || old_len > SIZE_MAX - 7 - dir_len) {
                    goto cleanup;
                }
                size_t entry_cap = (old_len > 0)
                                       ? (5 + dir_len + 1 + old_len + 1)
                                       : (5 + dir_len + 1);
                path_entry = malloc(entry_cap);
                if (path_entry == NULL) {
                    goto cleanup;
                }
                int path_len;
                if (old_path != NULL && old_path[0] != '\0') {
                    path_len = snprintf(path_entry, entry_cap, "PATH=%s:%s",
                                        dir, old_path);
                } else {
                    path_len = snprintf(path_entry, entry_cap, "PATH=%s", dir);
                }
                if (path_len <= 0 || (size_t)path_len >= entry_cap) {
                    goto cleanup;
                }
            }
        }
    }

    char **parent_env = *_NSGetEnviron();
    size_t env_count = 0;
    if (parent_env != NULL) {
        while (parent_env[env_count] != NULL) {
            env_count++;
        }
    }
    if (env_count > SIZE_MAX - 2) {
        goto cleanup;
    }
    child_env = calloc(env_count + 2, sizeof(*child_env));
    if (child_env == NULL) {
        goto cleanup;
    }
    bool path_replaced = false;
    for (size_t i = 0; i < env_count; i++) {
        const char *entry = parent_env[i];
        if (strncmp(entry, "PATH=", 5) == 0) {
            if (path_replaced) {
                continue;
            }
            const char *src_entry = (path_entry != NULL) ? path_entry : entry;
            char *dup = strdup(src_entry);
            if (dup == NULL) {
                goto cleanup;
            }
            child_env[env_out++] = dup;
            path_replaced = true;
            continue;
        }
        char *dup = strdup(entry);
        if (dup == NULL) {
            goto cleanup;
        }
        child_env[env_out++] = dup;
    }
    if (path_entry != NULL && !path_replaced) {
        char *dup = strdup(path_entry);
        if (dup == NULL) {
            goto cleanup;
        }
        child_env[env_out++] = dup;
    }
    child_env[env_out] = NULL;

    if (posix_spawnattr_init(&attr) != 0) {
        goto cleanup;
    }
    attr_init = true;

    sigset_t default_sigs;
    (void)sigemptyset(&default_sigs);
    (void)sigaddset(&default_sigs, SIGCHLD);
    (void)sigaddset(&default_sigs, SIGPIPE);
    if (posix_spawnattr_setsigdefault(&attr, &default_sigs) != 0 ||
        posix_spawnattr_setflags(&attr, (short)(POSIX_SPAWN_SETSIGDEF |
                                                POSIX_SPAWN_CLOEXEC_DEFAULT)) != 0) {
        goto cleanup;
    }

    if (posix_spawn_file_actions_init(&actions) != 0) {
        goto cleanup;
    }
    actions_init = true;

    if (posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                         O_RDONLY, 0) != 0 ||
        posix_spawn_file_actions_addinherit_np(&actions, STDOUT_FILENO) != 0 ||
        posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO) != 0) {
        goto cleanup;
    }

    pid_t pid = 0;
    char *const args[] = {"/bin/sh", script_path, NULL};
    (void)posix_spawn(&pid, "/bin/sh", &actions, &attr, args, child_env);

cleanup:
    if (actions_init) {
        (void)posix_spawn_file_actions_destroy(&actions);
    }
    if (attr_init) {
        (void)posix_spawnattr_destroy(&attr);
    }
    if (child_env != NULL) {
        for (size_t i = 0; i < env_out; i++) {
            free(child_env[i]);
        }
        free(child_env);
    }
    free(path_entry);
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

void schedule_bspmrc_launch(Daemon *d)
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

typedef struct {
    uint32_t window_id;
    pid_t pid;
    AXUIElementRef ax_ref;
    ParkRect saved;
    double rx;
    double ry;
    bool active;
} RestoreCandidate;

typedef struct {
    RestoreCandidate *items;
    size_t count;
    size_t capacity;
} RestoreCandidateList;

static void restore_candidate_list_free(RestoreCandidateList *list)
{
    if (list == NULL) {
        return;
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

static RestoreCandidate *restore_candidate_find(RestoreCandidateList *list,
                                                uint32_t window_id)
{
    if (list == NULL || window_id == 0) {
        return NULL;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (list->items[i].window_id == window_id) {
            return &list->items[i];
        }
    }
    return NULL;
}

static void restore_candidate_add(RestoreCandidateList *list,
                                  uint32_t window_id, pid_t pid,
                                  AXUIElementRef ax_ref, ParkRect saved)
{
    if (list == NULL || window_id == 0 || ax_ref == NULL ||
        restore_candidate_find(list, window_id) != NULL) {
        return;
    }
    if (list->count == list->capacity) {
        size_t new_capacity = list->capacity == 0 ? 32 : list->capacity * 2;
        RestoreCandidate *grown =
            realloc(list->items, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            return;
        }
        list->items = grown;
        list->capacity = new_capacity;
    }
    RestoreCandidate *c = &list->items[list->count++];
    memset(c, 0, sizeof(*c));
    c->window_id = window_id;
    c->pid = pid;
    c->ax_ref = ax_ref;
    c->saved = saved;
    c->active = true;
}

static ParkRect restore_default_frame(const Daemon *daemon)
{
    ParkRect bounds = {
        daemon->screen_rect.x,
        daemon->screen_rect.y,
        daemon->screen_rect.width,
        daemon->screen_rect.height,
    };
    if (!(bounds.width > 0.0) || !(bounds.height > 0.0)) {
        bounds = ax_get_main_display_bounds();
    }
    ParkRect frame = bounds;
    frame.width = bounds.width * 0.70;
    frame.height = bounds.height * 0.70;
    frame.x = bounds.x + (bounds.width - frame.width) * 0.5;
    frame.y = bounds.y + (bounds.height - frame.height) * 0.5;
    return frame;
}

static void restore_collect_node_walk(Daemon *daemon, int desktop_index,
                                      Node *node, RestoreCandidateList *list)
{
    if (node == NULL) {
        return;
    }
    if (!node_is_leaf(node)) {
        restore_collect_node_walk(daemon, desktop_index, node->first_child,
                                  list);
        restore_collect_node_walk(daemon, desktop_index, node->second_child,
                                  list);
        return;
    }
    if (node->window_id == 0 || node->ax_ref == NULL) {
        return;
    }
    TrackedWindow *tracked = tracked_get(daemon, node->window_id);
    bool should_restore = node->hidden ||
                          (tracked != NULL && tracked->is_hidden) ||
                          desktop_index != daemon->active_desktop;
    if (!should_restore) {
        return;
    }
    ParkRect saved = {0.0, 0.0, 0.0, 0.0};
    bool have_saved = false;
    const ParkedEntry *entry =
        parked_ledger_find_const(&daemon->parked_ledger, node->window_id);
    if (entry != NULL) {
        saved = (ParkRect){entry->x, entry->y, entry->width, entry->height};
        have_saved = saved.width > 0.0 && saved.height > 0.0;
    }
    if (!have_saved && node->floating && tracked != NULL &&
        tracked->has_saved_frame && tracked->saved_frame.width > 0.0 &&
        tracked->saved_frame.height > 0.0) {
        saved = (ParkRect){tracked->saved_frame.x, tracked->saved_frame.y,
                           tracked->saved_frame.width,
                           tracked->saved_frame.height};
        have_saved = true;
    }
    if (!have_saved && node->rect.width > 0.0 && node->rect.height > 0.0) {
        saved = (ParkRect){node->rect.x, node->rect.y, node->rect.width,
                           node->rect.height};
        have_saved = true;
    }
    if (!have_saved) {
        saved = restore_default_frame(daemon);
    }
    pid_t pid = 0;
    if (!tracked_get_pid(daemon, node->window_id, &pid) || pid <= 0) {
        if (AXUIElementGetPid((AXUIElementRef)node->ax_ref, &pid) !=
            kAXErrorSuccess) {
            pid = 0;
        }
    }
    restore_candidate_add(list, node->window_id, pid,
                          (AXUIElementRef)node->ax_ref, saved);
}

static void restore_candidates_clamp(Daemon *daemon, RestoreCandidateList *list,
                                     CFAbsoluteTime deadline)
{
    ParkRect displays[PARK_GEOM_MAX_DISPLAYS];
    size_t display_count =
        ax_get_active_display_bounds(displays, PARK_GEOM_MAX_DISPLAYS);
    ParkRect fallback = {
        daemon->work_rect.x,
        daemon->work_rect.y,
        daemon->work_rect.width,
        daemon->work_rect.height,
    };
    if (!(fallback.width > 0.0) || !(fallback.height > 0.0)) {
        fallback = (ParkRect){
            daemon->screen_rect.x,
            daemon->screen_rect.y,
            daemon->screen_rect.width,
            daemon->screen_rect.height,
        };
    }
    if (!(fallback.width > 0.0) || !(fallback.height > 0.0)) {
        fallback = ax_get_main_display_bounds();
    }
    for (size_t i = 0; i < list->count; i++) {
        RestoreCandidate *c = &list->items[i];
        pid_t pid = c->pid;
        if (pid <= 0 &&
            AXUIElementGetPid(c->ax_ref, &pid) != kAXErrorSuccess) {
            pid = 0;
        }
        c->pid = pid;
        double x = 0.0;
        double y = 0.0;
        double w = 0.0;
        double h = 0.0;
        ParkRect current = c->saved;
        if (CFAbsoluteTimeGetCurrent() < deadline &&
            ax_get_window_frame(c->ax_ref, &x, &y, &w, &h)) {
            current = (ParkRect){x, y, w, h};
        }
        double rx = fallback.x;
        double ry = fallback.y;
        if (!parked_clamp_restore_point(c->saved, current, displays,
                                        display_count, fallback, &rx, &ry)) {
            rx = fallback.x;
            ry = fallback.y;
        }
        c->rx = rx;
        c->ry = ry;
        c->active = true;
    }
}

void restore_hidden_windows(Daemon *daemon)
{
    if (daemon == NULL) {
        return;
    }
    bool previous = daemon->is_applying_layout;
    daemon->is_applying_layout = true;

    RestoreCandidateList candidates;
    memset(&candidates, 0, sizeof(candidates));
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        restore_collect_node_walk(daemon, i,
                                  daemon->desktops[i].tree.root, &candidates);
    }
    for (int s = 0; s < SCRATCHPAD_SLOTS; s++) {
        ScratchpadSlot *sp = &daemon->scratchpads[s];
        if (sp->window_id == 0 || sp->ax_ref == NULL) {
            continue;
        }
        if (sp->visible && sp->op_state != SP_OP_PENDING_SHOW) {
            continue;
        }
        ParkRect saved = {0.0, 0.0, 0.0, 0.0};
        bool have_saved = false;
        const ParkedEntry *entry =
            parked_ledger_find_const(&daemon->parked_ledger, sp->window_id);
        if (entry != NULL) {
            saved = (ParkRect){entry->x, entry->y, entry->width,
                               entry->height};
            have_saved = saved.width > 0.0 && saved.height > 0.0;
        }
        if (!have_saved && sp->has_frame && sp->frame.width > 0.0 &&
            sp->frame.height > 0.0) {
            saved = (ParkRect){sp->frame.x, sp->frame.y, sp->frame.width,
                               sp->frame.height};
            have_saved = true;
        }
        if (!have_saved) {
            saved = restore_default_frame(daemon);
        }
        pid_t pid = sp->pid;
        if (pid <= 0 && AXUIElementGetPid(sp->ax_ref, &pid) !=
                            kAXErrorSuccess) {
            pid = 0;
        }
        restore_candidate_add(&candidates, sp->window_id, pid, sp->ax_ref,
                              saved);
    }
    for (size_t i = 0; i < daemon->parked_ledger.count; i++) {
        const ParkedEntry *entry = &daemon->parked_ledger.entries[i];
        if (restore_candidate_find(&candidates, entry->window_id) != NULL) {
            continue;
        }
        AXUIElementRef ax_ref = NULL;
        Node *node = find_node_anywhere(daemon, entry->window_id, NULL);
        if (node != NULL && node->ax_ref != NULL) {
            ax_ref = (AXUIElementRef)node->ax_ref;
        } else {
            int slot =
                scratchpad_find_by_window_id(daemon, entry->window_id);
            if (slot >= 0 && daemon->scratchpads[slot].ax_ref != NULL) {
                ax_ref = daemon->scratchpads[slot].ax_ref;
            }
        }
        if (ax_ref == NULL) {
            continue;
        }
        ParkRect saved = {entry->x, entry->y, entry->width, entry->height};
        restore_candidate_add(&candidates, entry->window_id, entry->pid,
                              ax_ref, saved);
    }

    CFAbsoluteTime deadline = CFAbsoluteTimeGetCurrent() + 3.0;
    restore_candidates_clamp(daemon, &candidates, deadline);

    for (size_t i = 0; i < candidates.count; i++) {
        RestoreCandidate *c = &candidates.items[i];
        if (!c->active || ax_pid_is_throttled_status(c->pid)) {
            continue;
        }
        if (CFAbsoluteTimeGetCurrent() >= deadline) {
            break;
        }
        if (ax_move_only(c->ax_ref, c->rx, c->ry)) {
            (void)parked_ledger_remove(&daemon->parked_ledger,
                                       c->window_id);
            c->active = false;
        }
    }

    pid_t *tried_pids = NULL;
    size_t tried_count = 0;
    if (candidates.count > 0) {
        tried_pids = calloc(candidates.count, sizeof(*tried_pids));
    }
    if (tried_pids != NULL) {
        for (size_t i = 0; i < candidates.count; i++) {
            RestoreCandidate *c = &candidates.items[i];
            if (!c->active || c->pid <= 0 ||
                !ax_pid_is_throttled_status(c->pid)) {
                continue;
            }
            bool already_tried = false;
            for (size_t k = 0; k < tried_count; k++) {
                if (tried_pids[k] == c->pid) {
                    already_tried = true;
                    break;
                }
            }
            if (already_tried) {
                continue;
            }
            if (CFAbsoluteTimeGetCurrent() >= deadline) {
                break;
            }
            if (tried_count < candidates.count) {
                tried_pids[tried_count++] = c->pid;
            }
            if (ax_move_only_bypass_throttle(c->ax_ref, c->rx, c->ry)) {
                (void)parked_ledger_remove(&daemon->parked_ledger,
                                           c->window_id);
                c->active = false;
            }
        }
        free(tried_pids);
    }

    daemon->parked_ledger_dirty = !parked_ledger_save(&daemon->parked_ledger);
    restore_candidate_list_free(&candidates);

    daemon->is_applying_layout = previous;
    daemon->self_apply_guard_until =
        CFAbsoluteTimeGetCurrent() + SELF_APPLY_GUARD_SEC;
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

void load_default_rules(Daemon *daemon)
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

