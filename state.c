#include "bspm_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static SavedWindow g_saved_windows[MAX_TRACKED];
static size_t g_saved_window_count = 0;

size_t state_saved_window_count(void)
{
    return g_saved_window_count;
}

SavedWindow *state_saved_window_at(size_t index)
{
    if (index >= g_saved_window_count) {
        return NULL;
    }
    return &g_saved_windows[index];
}

void resolve_app_id(pid_t pid, char *out, size_t cap)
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

bool saved_pid_matches_app(const SavedWindow *saved, pid_t pid,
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

bool saved_app_matches(const SavedWindow *saved, const char *app_id)
{
    return saved->app_id[0] != '\0' && app_id != NULL && app_id[0] != '\0' &&
           strcmp(saved->app_id, app_id) == 0;
}

SavedWindow *find_saved_window(pid_t pid, const char *app_id,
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

int compare_restore_order(const void *a, const void *b)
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

void sanitize_title(const char *src, char *dst, size_t cap)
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

static bool validate_dir_component(const char *path, bool require_private)
{
    struct stat st;
    if (lstat(path, &st) != 0) {
        return false;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
        return false;
    }
    if (require_private && (st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        return false;
    }
    return true;
}

static bool ensure_dir_exists(const char *path, bool require_private)
{
    if (mkdir(path, 0700) != 0 && errno != EEXIST) {
        return false;
    }
    if (!validate_dir_component(path, require_private)) {
        return false;
    }
    if (require_private && chmod(path, 0700) != 0) {
        return false;
    }
    return true;
}

bool resolve_bspm_dir(char *out, size_t out_size, bool ensure_dir)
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
    char dir[PATH_MAX];
    const char *subdirs[] = {
        "Library",
        "Library/Application Support",
        "Library/Application Support/bspm",
    };
    for (size_t i = 0; i < 3; i++) {
        int dn = snprintf(dir, sizeof(dir), "%s/%s", home, subdirs[i]);
        if (dn <= 0 || (size_t)dn >= sizeof(dir)) {
            out[0] = '\0';
            return false;
        }
        bool require_private = (i == 2);
        if (ensure_dir) {
            if (!ensure_dir_exists(dir, require_private)) {
                out[0] = '\0';
                return false;
            }
        } else if (!validate_dir_component(dir, require_private)) {
            out[0] = '\0';
            return false;
        }
    }
    if (!validate_dir_component(out, true)) {
        out[0] = '\0';
        return false;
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

void state_save(Daemon *d)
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

void state_load(Daemon *d)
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
