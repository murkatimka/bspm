#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ApplicationServices/ApplicationServices.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include "ax.h"
#include "tree.h"

#define SOCKET_PATH "/tmp/bspm.socket"
#define DESKTOP_COUNT 9
#define SCAN_INTERVAL_SECONDS 1.0
#define COMMAND_MAX 512
#define RESPONSE_MAX 1024
#define DEFAULT_TOP_PADDING 38.0

typedef struct {
    Tree tree;
    uint32_t focused_window_id;
} Desktop;

typedef struct {
    pid_t pid;
    AxObserverHandle *observer;
} AppObserver;

typedef struct Daemon {
    Desktop desktops[DESKTOP_COUNT];
    int active_desktop;
    TreeRect screen_rect;
    double screen_max_x;
    double screen_max_y;
    double config_split_ratio;

    AppObserver *observers;
    size_t observer_count;
    size_t observer_capacity;

    CFSocketRef server_socket;
    CFRunLoopSourceRef server_source;
    CFRunLoopTimerRef scan_timer;
    CFSocketRef signal_socket;
    CFRunLoopSourceRef signal_source;
    bool running;
    bool syncing;
    bool is_applying_layout;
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

static void layout_tree_preserve(Tree *tree)
{
    FloatSnapshot snapshot;
    snapshot_init(&snapshot);
    capture_floating(tree, &snapshot);
    tree_layout(tree);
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

static Node *desktop_focused_node(Desktop *desktop)
{
    if (desktop->focused_window_id != 0) {
        Node *focused = tree_find_window(&desktop->tree, desktop->focused_window_id);
        if (focused != NULL && node_is_leaf(focused)) {
            return focused;
        }
    }
    Node *fallback = tree_biggest(&desktop->tree);
    desktop->focused_window_id = fallback != NULL ? fallback->window_id : 0;
    return fallback;
}

static void update_screen_bounds(Daemon *daemon)
{
    CGRect bounds = CGDisplayBounds(CGMainDisplayID());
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
    Node *leaf = tree_insert(&desktop->tree, target, window_id, retained);
    if (leaf == NULL) {
        CFRelease(retained);
        snapshot_free(&snapshot);
        return NULL;
    }

    if (target != NULL && target->split_type != SPLIT_NONE) {
        target->split_ratio = daemon->config_split_ratio;
    }
    leaf->floating = floating;
    tree_layout(&desktop->tree);
    restore_floating(&desktop->tree, &snapshot);
    if (floating && floating_rect != NULL) {
        leaf->rect = *floating_rect;
    }
    snapshot_free(&snapshot);
    return leaf;
}

static void remove_window_node(Daemon *daemon, int desktop_index, Node *node)
{
    Desktop *desktop = &daemon->desktops[desktop_index];
    uint32_t window_id = node->window_id;
    bool was_focused = desktop->focused_window_id == window_id;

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

    if (was_focused) {
        Node *next = tree_biggest(&desktop->tree);
        desktop->focused_window_id = next != NULL ? next->window_id : 0;
    }
}

static void move_node_hidden(Daemon *daemon, Node *node)
{
    node->hidden = true;
    if (node->ax_ref != NULL) {
        bool previous = daemon->is_applying_layout;
        daemon->is_applying_layout = true;
        ax_move_resize((AXUIElementRef)node->ax_ref,
                       CGRectMake(daemon->screen_max_x - 1.0,
                                  daemon->screen_max_y - 1.0,
                                  1.0, 1.0));
        daemon->is_applying_layout = previous;
    }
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
}

static void apply_visible_walk(Daemon *daemon, Node *node)
{
    if (node == NULL) {
        return;
    }
    if (!node_is_leaf(node)) {
        apply_visible_walk(daemon, node->first_child);
        apply_visible_walk(daemon, node->second_child);
        return;
    }
    node->hidden = false;
    if (node->ax_ref != NULL) {
        TreeRect r = node->rect;
        ax_move_resize((AXUIElementRef)node->ax_ref,
                       CGRectMake(r.x, r.y, r.width, r.height));
    }
}

static void apply_hidden_walk(Daemon *daemon, Node *node)
{
    if (node == NULL) {
        return;
    }
    if (!node_is_leaf(node)) {
        apply_hidden_walk(daemon, node->first_child);
        apply_hidden_walk(daemon, node->second_child);
        return;
    }
    move_node_hidden(daemon, node);
}

static void apply_desktop_frames(Daemon *daemon, int desktop_index, bool active)
{
    Desktop *desktop = &daemon->desktops[desktop_index];
    bool previous = daemon->is_applying_layout;
    daemon->is_applying_layout = true;
    if (active) {
        layout_tree_preserve(&desktop->tree);
        apply_visible_walk(daemon, desktop->tree.root);
    } else {
        apply_hidden_walk(daemon, desktop->tree.root);
    }
    daemon->is_applying_layout = previous;
}

static void update_active_desktop(Daemon *daemon)
{
    apply_desktop_frames(daemon, daemon->active_desktop, true);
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

static void update_focus_from_element(Daemon *daemon, AXUIElementRef element)
{
    if (element == NULL) {
        return;
    }

    for (int i = 0; i < DESKTOP_COUNT; i++) {
        Node *node = node_by_ax_element_walk(daemon->desktops[i].tree.root,
                                             element, NULL, i);
        if (node != NULL) {
            daemon->desktops[i].focused_window_id = node->window_id;
            return;
        }
    }

    CFTypeRef focused_ref = NULL;
    if (AXUIElementCopyAttributeValue(element, kAXFocusedWindowAttribute, &focused_ref) == kAXErrorSuccess &&
        focused_ref != NULL && CFGetTypeID(focused_ref) == AXUIElementGetTypeID()) {
        for (int i = 0; i < DESKTOP_COUNT; i++) {
            Node *node = node_by_ax_element_walk(daemon->desktops[i].tree.root,
                                                 (AXUIElementRef)focused_ref, NULL, i);
            if (node != NULL) {
                daemon->desktops[i].focused_window_id = node->window_id;
                break;
            }
        }
    }
    if (focused_ref != NULL) {
        CFRelease(focused_ref);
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

static bool ax_list_has_window(const AxWindowList *list, uint32_t window_id)
{
    for (size_t i = 0; i < list->count; i++) {
        if (list->windows[i].window_id == window_id) {
            return true;
        }
    }
    return false;
}

static bool sync_windows(Daemon *daemon, bool initial)
{
    if (daemon->syncing || daemon->is_applying_layout) {
        return false;
    }
    daemon->syncing = true;

    AxWindowList list;
    if (!ax_list_windows(&list)) {
        daemon->syncing = false;
        return false;
    }

    for (size_t i = 0; i < list.count; i++) {
        ensure_observer(daemon, list.windows[i].pid);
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

    bool needs_change = false;
    for (size_t i = 0; i < existing.count; i++) {
        if (!ax_list_has_window(&list, existing.items[i])) {
            needs_change = true;
            break;
        }
    }
    if (!needs_change) {
        for (size_t i = 0; i < list.count; i++) {
            if (find_node_anywhere(daemon, list.windows[i].window_id, NULL) == NULL) {
                needs_change = true;
                break;
            }
        }
    }
    if (!needs_change) {
        free(existing.items);
        ax_window_list_destroy(&list);
        daemon->syncing = false;
        return true;
    }

    for (size_t i = 0; i < existing.count; i++) {
        uint32_t window_id = existing.items[i];
        if (ax_list_has_window(&list, window_id)) {
            continue;
        }
        int desktop_index = -1;
        Node *node = find_node_anywhere(daemon, window_id, &desktop_index);
        if (node == NULL) {
            continue;
        }
        if (desktop_index == daemon->active_desktop &&
            daemon->desktops[desktop_index].focused_window_id == window_id) {
            removed_active_focus = true;
        }
        remove_window_node(daemon, desktop_index, node);
        changed = true;
    }
    free(existing.items);

    uint32_t last_added_id = 0;
    for (size_t i = 0; i < list.count; i++) {
        uint32_t window_id = list.windows[i].window_id;
        if (find_node_anywhere(daemon, window_id, NULL) != NULL) {
            continue;
        }
        Desktop *desktop = &daemon->desktops[daemon->active_desktop];
        Node *target = desktop_insert_target(desktop);
        Node *leaf = insert_window(daemon, desktop, target, window_id,
                                   list.windows[i].element, false, NULL);
        if (leaf == NULL) {
            continue;
        }
        desktop->focused_window_id = window_id;
        last_added_id = window_id;
        changed = true;
    }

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
    }
    return true;
}

static void daemon_event_callback(AXObserverRef observer, AXUIElementRef element,
                                  CFStringRef notification, void *context)
{
    (void)observer;
    Daemon *daemon = (Daemon *)context;
    if (daemon == NULL || notification == NULL || daemon->is_applying_layout) {
        return;
    }

    if (CFEqual(notification, kAXWindowCreatedNotification) ||
        CFEqual(notification, kAXUIElementDestroyedNotification)) {
        (void)sync_windows(daemon, false);
    } else if (CFEqual(notification, kAXFocusedWindowChangedNotification)) {
        update_focus_from_element(daemon, element);
    } else if (CFEqual(notification, kAXApplicationActivatedNotification)) {
        update_focus_from_element(daemon, element);
        (void)sync_windows(daemon, false);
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

static bool resolve_target_node(Daemon *daemon, Desktop *desktop, Node *current,
                                const char *arg, Node **target)
{
    if (strcmp(arg, "biggest") == 0) {
        *target = tree_biggest(&desktop->tree);
        return *target != NULL;
    }
    Direction direction;
    if (!parse_direction_arg(arg, &direction)) {
        return false;
    }
    *target = tree_neighbor(&desktop->tree, current, direction);
    (void)daemon;
    return *target != NULL;
}

static void switch_desktop(Daemon *daemon, int target)
{
    if (target != daemon->active_desktop) {
        apply_desktop_frames(daemon, daemon->active_desktop, false);
        daemon->active_desktop = target;
        apply_desktop_frames(daemon, target, true);
    }
    Node *focused = desktop_focused_node(&daemon->desktops[target]);
    if (focused != NULL && focused->ax_ref != NULL) {
        focus_window(daemon, (AXUIElementRef)focused->ax_ref);
    }
}

static bool resize_focused_node(Daemon *daemon, Desktop *desktop, Node *leaf,
                                const char *edge, double dx, double dy)
{
    bool horizontal = strcmp(edge, "left") == 0 || strcmp(edge, "right") == 0;
    bool vertical = strcmp(edge, "top") == 0 || strcmp(edge, "bottom") == 0;
    if (!horizontal && !vertical) {
        return false;
    }

    SplitType wanted = horizontal ? SPLIT_HORIZONTAL : SPLIT_VERTICAL;
    Node *ancestor = leaf->parent;
    while (ancestor != NULL && ancestor->split_type != wanted) {
        ancestor = ancestor->parent;
    }
    if (ancestor == NULL) {
        return false;
    }

    double span = horizontal ? ancestor->rect.width : ancestor->rect.height;
    if (!(span > 0.0)) {
        return false;
    }

    double delta;
    if (horizontal) {
        delta = (strcmp(edge, "left") == 0 ? -dx : dx) / span;
    } else {
        delta = (strcmp(edge, "top") == 0 ? -dy : dy) / span;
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

    if (source->focused_window_id == window_id) {
        Node *next = tree_biggest(&source->tree);
        source->focused_window_id = next != NULL ? next->window_id : 0;
    }

    Desktop *target = &daemon->desktops[target_index];
    Node *insert_target = desktop_insert_target(target);
    Node *new_leaf = insert_window(daemon, target, insert_target, window_id,
                                   (AXUIElementRef)ax_ref, floating, &floating_rect);
    CFRelease((AXUIElementRef)ax_ref);
    if (new_leaf != NULL) {
        target->focused_window_id = window_id;
        move_node_hidden(daemon, new_leaf);
    }

    update_active_desktop(daemon);
    Node *focused = desktop_focused_node(source);
    if (focused != NULL && focused->ax_ref != NULL) {
        focus_window(daemon, (AXUIElementRef)focused->ax_ref);
    }
    return new_leaf != NULL;
}

static void handle_command(Daemon *daemon, char *line, char *response, size_t response_size)
{
    char *argv[16];
    int argc = tokenize_command(line, argv, 16);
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

    if (strcmp(argv[0], "desktop") == 0 && argc == 3 &&
        strcmp(argv[1], "-f") == 0) {
        int target = -1;
        if (!parse_desktop_arg(argv[2], &target)) {
            snprintf(response, response_size, "err: invalid desktop\n");
            return;
        }
        switch_desktop(daemon, target);
        snprintf(response, response_size, "ok\n");
        return;
    }

    if (strcmp(argv[0], "wm") == 0 && argc == 2 && strcmp(argv[1], "-r") == 0) {
        update_screen_bounds(daemon);
        for (int i = 0; i < DESKTOP_COUNT; i++) {
            daemon->desktops[i].tree.bounds = daemon->screen_rect;
        }
        for (int i = 0; i < DESKTOP_COUNT; i++) {
            apply_desktop_frames(daemon, i, i == daemon->active_desktop);
        }
        snprintf(response, response_size, "ok\n");
        return;
    }

    if (strcmp(argv[0], "config") == 0 && argc == 3) {
        double value = 0.0;
        if (!parse_double_arg(argv[2], &value)) {
            snprintf(response, response_size, "err: invalid value\n");
            return;
        }
        if (strcmp(argv[1], "window_gap") == 0) {
            if (value < 0.0) {
                snprintf(response, response_size, "err: negative gap\n");
                return;
            }
            for (int i = 0; i < DESKTOP_COUNT; i++) {
                daemon->desktops[i].tree.window_gap = value;
            }
        } else if (strcmp(argv[1], "top_padding") == 0) {
            if (value < 0.0) {
                snprintf(response, response_size, "err: negative padding\n");
                return;
            }
            for (int i = 0; i < DESKTOP_COUNT; i++) {
                daemon->desktops[i].tree.top_padding = value;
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
        } else {
            snprintf(response, response_size, "err: unknown config key\n");
            return;
        }
        update_active_desktop(daemon);
        snprintf(response, response_size, "ok\n");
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
                desktop->focused_window_id = target->window_id;
                if (target->ax_ref != NULL) {
                    focus_window(daemon, (AXUIElementRef)target->ax_ref);
                }
            } else if (target != focused) {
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
                Node *new_focus = tree_find_window(&desktop->tree, focus_id);
                if (new_focus != NULL && new_focus->ax_ref != NULL) {
                    focus_window(daemon, (AXUIElementRef)new_focus->ax_ref);
                }
            }
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (argc == 5 && strcmp(argv[1], "-z") == 0) {
            Node *focused = desktop_focused_node(desktop);
            if (focused == NULL) {
                snprintf(response, response_size, "err: no focused window\n");
                return;
            }
            double dx = 0.0;
            double dy = 0.0;
            if (!parse_double_arg(argv[3], &dx) || !parse_double_arg(argv[4], &dy)) {
                snprintf(response, response_size, "err: invalid delta\n");
                return;
            }
            if (!resize_focused_node(daemon, desktop, focused, argv[2], dx, dy)) {
                snprintf(response, response_size, "err: cannot resize\n");
                return;
            }
            update_active_desktop(daemon);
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
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (argc == 3 && strcmp(argv[1], "-t") == 0) {
            Node *focused = desktop_focused_node(desktop);
            if (focused == NULL) {
                snprintf(response, response_size, "err: no focused window\n");
                return;
            }
            if (strcmp(argv[2], "tiled") == 0) {
                focused->floating = false;
            } else if (strcmp(argv[2], "floating") == 0) {
                focused->floating = true;
            } else {
                snprintf(response, response_size, "err: invalid mode\n");
                return;
            }
            update_active_desktop(daemon);
            snprintf(response, response_size, "ok\n");
            return;
        }

        if (argc == 3 && strcmp(argv[1], "-d") == 0) {
            int target = -1;
            if (!parse_desktop_arg(argv[2], &target)) {
                snprintf(response, response_size, "err: invalid desktop\n");
                return;
            }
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
    return true;
}

static bool setup_socket_server(Daemon *daemon)
{
    (void)unlink(SOCKET_PATH);

    CFSocketContext context = {0, daemon, NULL, NULL, NULL};
    CFSocketRef socket_ref = CFSocketCreate(kCFAllocatorDefault, AF_UNIX, SOCK_STREAM, 0,
                                            kCFSocketAcceptCallBack,
                                            socket_accept_callback, &context);
    if (socket_ref == NULL) {
        return false;
    }

    struct sockaddr_un address;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", SOCKET_PATH);
    address.sun_len = (uint8_t)SUN_LEN(&address);
    socklen_t address_length = (socklen_t)SUN_LEN(&address);
    CFDataRef address_data = CFDataCreate(kCFAllocatorDefault,
                                          (const UInt8 *)&address,
                                          (CFIndex)address_length);
    if (address_data == NULL) {
        CFRelease(socket_ref);
        return false;
    }

    CFSocketError error = CFSocketSetAddress(socket_ref, address_data);
    CFRelease(address_data);
    if (error != kCFSocketSuccess) {
        CFSocketInvalidate(socket_ref);
        CFRelease(socket_ref);
        (void)unlink(SOCKET_PATH);
        return false;
    }

    CFRunLoopSourceRef source = CFSocketCreateRunLoopSource(kCFAllocatorDefault, socket_ref, 0);
    if (source == NULL) {
        CFSocketInvalidate(socket_ref);
        CFRelease(socket_ref);
        (void)unlink(SOCKET_PATH);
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

static void cleanup_daemon(Daemon *daemon)
{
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
    (void)unlink(SOCKET_PATH);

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
    }
}

int main(void)
{
    if (!ax_check_permissions()) {
        return 1;
    }

    Daemon daemon;
    memset(&daemon, 0, sizeof(daemon));
    daemon.active_desktop = 0;
    daemon.config_split_ratio = 0.5;
    daemon.running = true;

    update_screen_bounds(&daemon);
    for (int i = 0; i < DESKTOP_COUNT; i++) {
        tree_init(&daemon.desktops[i].tree, daemon.screen_rect);
        daemon.desktops[i].tree.top_padding = DEFAULT_TOP_PADDING;
        daemon.desktops[i].focused_window_id = 0;
    }

    if (!setup_signals(&daemon)) {
        fputs("bspm: failed to initialize signal handling\n", stderr);
        cleanup_daemon(&daemon);
        return 1;
    }
    if (!setup_socket_server(&daemon)) {
        fprintf(stderr, "bspm: failed to create socket %s: %s\n", SOCKET_PATH, strerror(errno));
        cleanup_daemon(&daemon);
        return 1;
    }
    if (!setup_scan_timer(&daemon)) {
        fputs("bspm: failed to create scan timer\n", stderr);
        cleanup_daemon(&daemon);
        return 1;
    }

    (void)sync_windows(&daemon, true);

    CFRunLoopRun();
    daemon.running = false;
    cleanup_daemon(&daemon);
    return 0;
}
