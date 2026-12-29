#include "bspm_internal.h"

#include <CoreFoundation/CoreFoundation.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

static char g_socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];

static bool path_has_dotdot_component(const char *path)
{
    const char *cursor = path;
    while (*cursor != '\0') {
        while (*cursor == '/') {
            cursor++;
        }
        const char *start = cursor;
        while (*cursor != '\0' && *cursor != '/') {
            cursor++;
        }
        size_t length = (size_t)(cursor - start);
        if (length == 2 && start[0] == '.' && start[1] == '.') {
            return true;
        }
    }
    return false;
}

static bool validate_socket_parent(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (slash == NULL || slash[1] == '\0') {
        return false;
    }
    char parent[PATH_MAX];
    size_t parent_len = (size_t)(slash - path);
    if (parent_len == 0) {
        parent[0] = '/';
        parent[1] = '\0';
    } else {
        if (parent_len >= sizeof(parent)) {
            return false;
        }
        memcpy(parent, path, parent_len);
        parent[parent_len] = '\0';
    }
    struct stat st;
    if (lstat(parent, &st) != 0) {
        return false;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
        return false;
    }
    if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        return false;
    }
    return true;
}

static bool resolve_socket_path(char *out, size_t out_size, bool ensure_dir)
{
    if (out == NULL || out_size == 0) {
        return false;
    }
    out[0] = '\0';
    const char *override = getenv("BSPM_SOCKET");
    if (override != NULL && override[0] != '\0') {
        size_t length = strlen(override);
        if (override[0] != '/' ||
            length >= sizeof(((struct sockaddr_un *)0)->sun_path) ||
            length >= out_size ||
            path_has_dotdot_component(override) ||
            override[length - 1] == '/' ||
            !validate_socket_parent(override)) {
            out[0] = '\0';
            return false;
        }
        memcpy(out, override, length + 1);
        return true;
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

static void unlink_owned_socket_path(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return;
    }
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode) &&
        st.st_uid == getuid()) {
        (void)unlink(path);
    }
}

static IpcServerResult probe_existing_socket(const char *path)
{
    size_t path_len = strlen(path);
    if (path_len == 0 ||
        path_len >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        return IPC_SERVER_ERROR;
    }
    struct sockaddr_un address;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, path_len + 1);
    address.sun_len = (uint8_t)SUN_LEN(&address);

    int probe_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (probe_fd < 0) {
        return IPC_SERVER_ERROR;
    }
    set_cloexec(probe_fd);
    int flags = fcntl(probe_fd, F_GETFL, 0);
    if (flags < 0 || fcntl(probe_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(probe_fd);
        return IPC_SERVER_ERROR;
    }
    int rc = connect(probe_fd, (struct sockaddr *)&address,
                     (socklen_t)SUN_LEN(&address));
    if (rc == 0) {
        close(probe_fd);
        return IPC_SERVER_ALREADY_RUNNING;
    }
    int err = errno;
    close(probe_fd);
    if (err == EINPROGRESS || err == EAGAIN) {
        return IPC_SERVER_ALREADY_RUNNING;
    }
    if (err == ECONNREFUSED || err == ENOENT) {
        return IPC_SERVER_OK;
    }
    return IPC_SERVER_ERROR;
}

static IpcServerResult remove_existing_socket(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) {
        return errno == ENOENT ? IPC_SERVER_OK : IPC_SERVER_ERROR;
    }
    if (!S_ISSOCK(st.st_mode) || st.st_uid != getuid()) {
        return IPC_SERVER_ERROR;
    }
    IpcServerResult probe = probe_existing_socket(path);
    if (probe == IPC_SERVER_ALREADY_RUNNING) {
        return IPC_SERVER_ALREADY_RUNNING;
    }
    if (probe != IPC_SERVER_OK) {
        return IPC_SERVER_ERROR;
    }
    if (unlink(path) != 0) {
        return errno == ENOENT ? IPC_SERVER_OK : IPC_SERVER_ERROR;
    }
    return IPC_SERVER_OK;
}

const char *ipc_socket_path(void)
{
    return g_socket_path;
}

void set_cloexec(int fd)
{
    if (fd < 0) {
        return;
    }
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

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

void broadcast_status(Daemon *d)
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

void broadcast_warning(Daemon *d, const char *msg)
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

bool parse_double_arg(const char *text, double *value)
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

bool parse_desktop_arg(const char *text, int *index)
{
    if (text == NULL || text[0] < '1' || text[0] > '9' || text[1] != '\0') {
        return false;
    }
    *index = text[0] - '1';
    return true;
}

bool parse_park_corner_arg(const char *text, AxParkCorner *corner)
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

const char *park_corner_name(AxParkCorner corner)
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

bool parse_park_display_arg(const char *text, int *display)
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

bool parse_direction_arg(const char *text, Direction *direction)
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
                ax_invalidate_park_cache();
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
                ax_invalidate_park_cache();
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
            if (daemon->layout_mode == TREE_LAYOUT_MASTER_STACK &&
                active_desktop_violates_learned_min_size(daemon)) {
                daemon->master_ratio = prev_master_ratio;
                relayout_desktop_tree(daemon, daemon->active_desktop);
                snprintf(response, response_size, "ok\n");
                return;
            }
            apply_desktop_frames(daemon, daemon->active_desktop, true);
            if (daemon->layout_mode == TREE_LAYOUT_MASTER_STACK &&
                active_desktop_has_min_size_overflow(daemon)) {
                daemon->master_ratio = prev_master_ratio;
                apply_desktop_frames(daemon, daemon->active_desktop, true);
                snprintf(response, response_size, "ok\n");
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
                    if (active_desktop_violates_learned_min_size(daemon)) {
                        target->stack_weight = prev_target_weight;
                        if (partner != NULL) {
                            partner->stack_weight = prev_partner_weight;
                        }
                        relayout_desktop_tree(daemon, daemon->active_desktop);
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
                        snprintf(response, response_size, "ok\n");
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
                if (active_desktop_violates_learned_min_size(daemon)) {
                    restore_ratio_snapshot(&ratio_snapshot);
                    relayout_desktop_tree(daemon, daemon->active_desktop);
                    snprintf(response, response_size, "ok\n");
                    return;
                }
                apply_desktop_frames(daemon, daemon->active_desktop,
                                     true);
                if (active_desktop_has_min_size_overflow(daemon)) {
                    restore_ratio_snapshot(&ratio_snapshot);
                    apply_desktop_frames(daemon, daemon->active_desktop,
                                         true);
                    snprintf(response, response_size, "ok\n");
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
                if (active_desktop_violates_learned_min_size(daemon)) {
                    daemon->master_ratio = prev_ratio;
                    relayout_desktop_tree(daemon, daemon->active_desktop);
                    snprintf(response, response_size, "ok\n");
                    return;
                }
                apply_desktop_frames(daemon, daemon->active_desktop, true);
                if (active_desktop_has_min_size_overflow(daemon)) {
                    daemon->master_ratio = prev_ratio;
                    apply_desktop_frames(daemon, daemon->active_desktop, true);
                    snprintf(response, response_size, "ok\n");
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
            if (active_desktop_violates_learned_min_size(daemon)) {
                if (resize_ancestor != NULL) {
                    resize_ancestor->split_ratio = prev_split_ratio;
                }
                relayout_desktop_tree(daemon, daemon->active_desktop);
                snprintf(response, response_size, "ok\n");
                return;
            }
            apply_desktop_frames(daemon, daemon->active_desktop, true);
            if (active_desktop_has_min_size_overflow(daemon)) {
                if (resize_ancestor != NULL) {
                    resize_ancestor->split_ratio = prev_split_ratio;
                }
                apply_desktop_frames(daemon, daemon->active_desktop, true);
                snprintf(response, response_size, "ok\n");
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
    uid_t peer_uid = (uid_t)-1;
    gid_t peer_gid = (gid_t)-1;
    if (getpeereid(client_fd, &peer_uid, &peer_gid) != 0 ||
        peer_uid != getuid()) {
        close(client_fd);
        return;
    }
    set_cloexec(client_fd);

    int one = 1;
    (void)setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval timeout;
    timeout.tv_sec = 1;
    timeout.tv_usec = 0;
    (void)setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    char command[COMMAND_MAX + 1];
    size_t total = 0;
    bool too_long = false;
    for (;;) {
        ssize_t received = recv(client_fd, command + total,
                                sizeof(command) - total, 0);
        if (received < 0 && errno == EINTR) {
            continue;
        }
        if (received < 0) {
            close(client_fd);
            return;
        }
        if (received == 0) {
            break;
        }
        total += (size_t)received;
        size_t terminator = SIZE_MAX;
        for (size_t i = 0; i < total; i++) {
            if (command[i] == '\n' || command[i] == '\0') {
                terminator = i;
                break;
            }
        }
        if (terminator != SIZE_MAX) {
            if (terminator >= COMMAND_MAX) {
                too_long = true;
            } else {
                total = terminator;
            }
            break;
        }
        if (total >= COMMAND_MAX) {
            too_long = true;
            break;
        }
    }
    if (too_long) {
        const char error_msg[] = "err command too long\n";
        send_all(client_fd, error_msg, sizeof(error_msg) - 1);
        close(client_fd);
        return;
    }
    command[total] = '\0';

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

IpcServerResult setup_socket_server(Daemon *daemon)
{
    daemon->socket_bound = false;
    if (!resolve_socket_path(g_socket_path, sizeof(g_socket_path), true)) {
        fprintf(stderr,
                "bspm: socket path is unset or exceeds %zu bytes (set BSPM_SOCKET)\n",
                sizeof(g_socket_path) - 1);
        return IPC_SERVER_ERROR;
    }
    IpcServerResult existing = remove_existing_socket(g_socket_path);
    if (existing != IPC_SERVER_OK) {
        g_socket_path[0] = '\0';
        return existing;
    }

    CFSocketContext context = {0, daemon, NULL, NULL, NULL};
    CFSocketRef socket_ref = CFSocketCreate(kCFAllocatorDefault, AF_UNIX, SOCK_STREAM, 0,
                                            kCFSocketAcceptCallBack,
                                            socket_accept_callback, &context);
    if (socket_ref == NULL) {
        g_socket_path[0] = '\0';
        return IPC_SERVER_ERROR;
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
        return IPC_SERVER_ERROR;
    }

    mode_t old_umask = umask(0077);
    CFSocketError error = CFSocketSetAddress(socket_ref, address_data);
    (void)umask(old_umask);
    CFRelease(address_data);
    if (error != kCFSocketSuccess) {
        CFSocketInvalidate(socket_ref);
        CFRelease(socket_ref);
        unlink_owned_socket_path(g_socket_path);
        g_socket_path[0] = '\0';
        return IPC_SERVER_ERROR;
    }
    struct stat socket_st;
    if (lstat(g_socket_path, &socket_st) != 0 ||
        !S_ISSOCK(socket_st.st_mode) ||
        socket_st.st_uid != getuid()) {
        CFSocketInvalidate(socket_ref);
        CFRelease(socket_ref);
        unlink_owned_socket_path(g_socket_path);
        g_socket_path[0] = '\0';
        return IPC_SERVER_ERROR;
    }
    if (chmod(g_socket_path, 0600) != 0 ||
        lstat(g_socket_path, &socket_st) != 0 ||
        !S_ISSOCK(socket_st.st_mode) ||
        socket_st.st_uid != getuid() ||
        (socket_st.st_mode & 077) != 0) {
        CFSocketInvalidate(socket_ref);
        CFRelease(socket_ref);
        unlink_owned_socket_path(g_socket_path);
        g_socket_path[0] = '\0';
        return IPC_SERVER_ERROR;
    }
    set_cloexec(CFSocketGetNative(socket_ref));

    CFRunLoopSourceRef source = CFSocketCreateRunLoopSource(kCFAllocatorDefault, socket_ref, 0);
    if (source == NULL) {
        CFSocketInvalidate(socket_ref);
        CFRelease(socket_ref);
        unlink_owned_socket_path(g_socket_path);
        g_socket_path[0] = '\0';
        return IPC_SERVER_ERROR;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
    daemon->server_socket = socket_ref;
    daemon->server_source = source;
    daemon->socket_bound = true;
    return IPC_SERVER_OK;
}

void ipc_cleanup_server(Daemon *daemon)
{
    for (size_t i = 0; i < 8; i++) {
        if (daemon->subscribers[i] >= 0) {
            close(daemon->subscribers[i]);
            daemon->subscribers[i] = -1;
        }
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
        if (daemon->socket_bound && daemon->lock_fd >= 0) {
            unlink_owned_socket_path(g_socket_path);
        }
        g_socket_path[0] = '\0';
    }
    daemon->socket_bound = false;
}
