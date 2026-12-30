#include "parked_ledger.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void parked_ledger_init(ParkedLedger *ledger)
{
    if (ledger != NULL) {
        ledger->count = 0;
    }
}

void parked_sanitize_app_id(const char *src, char *dst, size_t cap)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    size_t out = 0;
    if (src != NULL) {
        for (const unsigned char *p = (const unsigned char *)src;
             *p != '\0' && out + 1 < cap; p++) {
            unsigned char c = *p;
            if (c <= 0x20 || c == 0x7f) {
                c = '_';
            }
            dst[out++] = (char)c;
        }
    }
    if (out == 0) {
        if (cap >= 2) {
            dst[out++] = '-';
        }
    }
    dst[out] = '\0';
}

static bool parked_entry_valid(const ParkedEntry *entry)
{
    if (entry == NULL) {
        return false;
    }
    if (entry->window_id == 0 || entry->pid <= 0) {
        return false;
    }
    if (!isfinite(entry->x) || !isfinite(entry->y) ||
        !isfinite(entry->width) || !isfinite(entry->height)) {
        return false;
    }
    if (!(entry->width > 0.0) || !(entry->height > 0.0)) {
        return false;
    }
    return true;
}

ParkedEntry *parked_ledger_find(ParkedLedger *ledger, uint32_t window_id)
{
    if (ledger == NULL || window_id == 0) {
        return NULL;
    }
    for (size_t i = 0; i < ledger->count; i++) {
        if (ledger->entries[i].window_id == window_id) {
            return &ledger->entries[i];
        }
    }
    return NULL;
}

const ParkedEntry *parked_ledger_find_const(const ParkedLedger *ledger,
                                            uint32_t window_id)
{
    if (ledger == NULL || window_id == 0) {
        return NULL;
    }
    for (size_t i = 0; i < ledger->count; i++) {
        if (ledger->entries[i].window_id == window_id) {
            return &ledger->entries[i];
        }
    }
    return NULL;
}

bool parked_ledger_upsert(ParkedLedger *ledger, const ParkedEntry *entry)
{
    if (ledger == NULL || !parked_entry_valid(entry)) {
        return false;
    }
    ParkedEntry clean = *entry;
    if (entry->app_id[0] == '\0') {
        clean.app_id[0] = '\0';
    } else {
        parked_sanitize_app_id(entry->app_id, clean.app_id,
                               sizeof(clean.app_id));
    }

    ParkedEntry *existing = parked_ledger_find(ledger, clean.window_id);
    if (existing != NULL) {
        *existing = clean;
        return true;
    }
    if (ledger->count >= PARKED_LEDGER_MAX) {
        return false;
    }
    ledger->entries[ledger->count++] = clean;
    return true;
}

bool parked_ledger_remove(ParkedLedger *ledger, uint32_t window_id)
{
    if (ledger == NULL || window_id == 0) {
        return false;
    }
    for (size_t i = 0; i < ledger->count; i++) {
        if (ledger->entries[i].window_id == window_id) {
            if (i + 1 < ledger->count) {
                memmove(&ledger->entries[i], &ledger->entries[i + 1],
                        (ledger->count - i - 1) * sizeof(ledger->entries[0]));
            }
            ledger->count--;
            return true;
        }
    }
    return false;
}

bool parked_ledger_serialize(const ParkedLedger *ledger, char *out,
                             size_t cap, size_t *out_len)
{
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (ledger == NULL || out == NULL || cap == 0) {
        return false;
    }
    size_t used = 0;
    int n = snprintf(out, cap, "version %d\n", PARKED_LEDGER_VERSION);
    if (n < 0 || (size_t)n >= cap) {
        return false;
    }
    used = (size_t)n;

    for (size_t i = 0; i < ledger->count; i++) {
        const ParkedEntry *e = &ledger->entries[i];
        char app_id[sizeof(e->app_id)];
        parked_sanitize_app_id(e->app_id, app_id, sizeof(app_id));
        n = snprintf(out + used, cap - used,
                     "entry %" PRIu32 " %ld %" PRIu64 " %" PRIu64
                     " %.17g %.17g %.17g %.17g %s\n",
                     e->window_id, (long)e->pid, e->proc_start_sec,
                     e->proc_start_usec, e->x, e->y, e->width, e->height,
                     app_id);
        if (n < 0 || (size_t)n >= cap - used) {
            return false;
        }
        used += (size_t)n;
    }
    if (out_len != NULL) {
        *out_len = used;
    }
    return true;
}

static bool parse_u64_token(const char *token, uint64_t *out)
{
    if (token == NULL || token[0] == '\0' || out == NULL) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)token; *p != '\0';
         p++) {
        if (!isdigit(*p)) {
            return false;
        }
    }
    errno = 0;
    char *end = NULL;
    unsigned long long value = strtoull(token, &end, 10);
    if (errno == ERANGE || end == token || (end != NULL && *end != '\0')) {
        return false;
    }
    *out = (uint64_t)value;
    return true;
}

static bool parse_double_token(const char *token, double *out)
{
    if (token == NULL || token[0] == '\0' || out == NULL) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    double value = strtod(token, &end);
    if (errno == ERANGE || end == token || (end != NULL && *end != '\0') ||
        !isfinite(value)) {
        return false;
    }
    *out = value;
    return true;
}

static bool parse_entry_line(const char *line, ParkedEntry *out)
{
    char copy[1024];
    size_t len = strlen(line);
    if (len == 0 || len >= sizeof(copy)) {
        return false;
    }
    memcpy(copy, line, len + 1);

    char *tokens[11];
    size_t count = 0;
    char *p = copy;
    while (*p != '\0' && count < 11) {
        while (*p == ' ' || *p == '\t' || *p == '\r') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        tokens[count++] = p;
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r') {
            p++;
        }
        if (*p != '\0') {
            *p = '\0';
            p++;
        }
    }
    if (count != 10 || strcmp(tokens[0], "entry") != 0) {
        return false;
    }

    uint64_t wid64 = 0;
    uint64_t pid64 = 0;
    uint64_t sec = 0;
    uint64_t usec = 0;
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
    if (!parse_u64_token(tokens[1], &wid64) || wid64 == 0 ||
        wid64 > UINT32_MAX) {
        return false;
    }
    if (!parse_u64_token(tokens[2], &pid64) || pid64 == 0 ||
        pid64 > INT32_MAX) {
        return false;
    }
    if (!parse_u64_token(tokens[3], &sec)) {
        return false;
    }
    if (!parse_u64_token(tokens[4], &usec) || usec >= 1000000u) {
        return false;
    }
    if (!parse_double_token(tokens[5], &x) ||
        !parse_double_token(tokens[6], &y) ||
        !parse_double_token(tokens[7], &w) ||
        !parse_double_token(tokens[8], &h)) {
        return false;
    }
    if (!(w > 0.0) || !(h > 0.0)) {
        return false;
    }

    ParkedEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.window_id = (uint32_t)wid64;
    entry.pid = (pid_t)pid64;
    entry.proc_start_sec = sec;
    entry.proc_start_usec = usec;
    entry.x = x;
    entry.y = y;
    entry.width = w;
    entry.height = h;
    if (strcmp(tokens[9], "-") == 0) {
        entry.app_id[0] = '\0';
    } else {
        parked_sanitize_app_id(tokens[9], entry.app_id,
                               sizeof(entry.app_id));
    }
    *out = entry;
    return true;
}

bool parked_ledger_parse(ParkedLedger *ledger, const char *text, size_t len)
{
    if (ledger == NULL) {
        return false;
    }
    parked_ledger_init(ledger);
    if (text == NULL || len == 0) {
        return true;
    }

    bool saw_header = false;
    size_t pos = 0;
    while (pos < len) {
        size_t end = pos;
        while (end < len && text[end] != '\n') {
            end++;
        }
        size_t line_len = end - pos;
        if (line_len > 0 && text[pos + line_len - 1] == '\r') {
            line_len--;
        }
        char line[1024];
        bool line_ok = line_len < sizeof(line);
        if (line_ok) {
            memcpy(line, text + pos, line_len);
            line[line_len] = '\0';
        }
        pos = end < len ? end + 1 : len;

        if (!saw_header) {
            if (!line_ok || strcmp(line, "version 1") != 0) {
                return false;
            }
            saw_header = true;
            continue;
        }
        if (!line_ok || line[0] == '\0') {
            continue;
        }
        ParkedEntry entry;
        if (!parse_entry_line(line, &entry)) {
            continue;
        }
        (void)parked_ledger_upsert(ledger, &entry);
    }
    return saw_header;
}

static bool park_rect_valid(ParkRect r)
{
    return isfinite(r.x) && isfinite(r.y) && isfinite(r.width) &&
           isfinite(r.height) && r.width > 0.0 && r.height > 0.0;
}

bool parked_clamp_restore_point(ParkRect saved, ParkRect current_size,
                                const ParkRect *displays, size_t display_count,
                                ParkRect fallback_visible,
                                double *out_x, double *out_y)
{
    if (out_x == NULL || out_y == NULL) {
        return false;
    }
    ParkRect fallback = fallback_visible;
    if (!park_rect_valid(fallback) && displays != NULL && display_count > 0) {
        fallback = displays[0];
    }
    bool have_fallback = park_rect_valid(fallback);

    double saved_w = 0.0;
    double saved_h = 0.0;
    if (isfinite(saved.width) && saved.width > 0.0) {
        saved_w = saved.width;
    } else if (isfinite(current_size.width) && current_size.width > 0.0) {
        saved_w = current_size.width;
    } else if (have_fallback) {
        saved_w = fallback.width;
    }
    if (isfinite(saved.height) && saved.height > 0.0) {
        saved_h = saved.height;
    } else if (isfinite(current_size.height) && current_size.height > 0.0) {
        saved_h = current_size.height;
    } else if (have_fallback) {
        saved_h = fallback.height;
    }

    double sx = isfinite(saved.x) ? saved.x
                                  : (have_fallback ? fallback.x : 0.0);
    double sy = isfinite(saved.y) ? saved.y
                                  : (have_fallback ? fallback.y : 0.0);

    if (displays != NULL && display_count > 0 && saved_w > 0.0 &&
        saved_h > 0.0) {
        ParkRect candidate = {sx, sy, saved_w, saved_h};
        if (!park_geom_is_frame_offscreen(&candidate, displays, display_count,
                                          PARKED_LEDGER_SLIVER_PX)) {
            *out_x = sx;
            *out_y = sy;
            return true;
        }
    }

    if (!have_fallback) {
        *out_x = sx;
        *out_y = sy;
        return false;
    }

    double clamp_w = 0.0;
    double clamp_h = 0.0;
    if (isfinite(current_size.width) && current_size.width > 0.0) {
        clamp_w = current_size.width;
    } else if (saved_w > 0.0) {
        clamp_w = saved_w;
    } else {
        clamp_w = fallback.width;
    }
    if (isfinite(current_size.height) && current_size.height > 0.0) {
        clamp_h = current_size.height;
    } else if (saved_h > 0.0) {
        clamp_h = saved_h;
    } else {
        clamp_h = fallback.height;
    }

    double min_x = fallback.x;
    double max_x = fallback.x + fallback.width - clamp_w;
    if (max_x < min_x) {
        max_x = min_x;
    }
    double min_y = fallback.y;
    double max_y = fallback.y + fallback.height - clamp_h;
    if (max_y < min_y) {
        max_y = min_y;
    }

    double x = sx;
    if (!isfinite(x) || x < min_x) {
        x = min_x;
    } else if (x > max_x) {
        x = max_x;
    }
    double y = sy;
    if (!isfinite(y) || y < min_y) {
        y = min_y;
    } else if (y > max_y) {
        y = max_y;
    }

    *out_x = x;
    *out_y = y;
    return true;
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

static bool resolve_parked_path(char *out, size_t out_size, bool ensure_dir)
{
    if (out == NULL || out_size == 0) {
        return false;
    }
    out[0] = '\0';
    char dir[PATH_MAX];
    if (!resolve_bspm_dir(dir, sizeof(dir), ensure_dir)) {
        return false;
    }
    int n = snprintf(out, out_size, "%s/bspm.parked", dir);
    if (n <= 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

bool parked_ledger_save(const ParkedLedger *ledger)
{
    if (ledger == NULL) {
        return false;
    }
    char path[PATH_MAX];
    if (!resolve_parked_path(path, sizeof(path), true)) {
        return false;
    }
    if (ledger->count == 0) {
        if (unlink(path) != 0 && errno != ENOENT) {
            return false;
        }
        return true;
    }

    size_t cap = 64 + ledger->count * 512;
    char *buf = malloc(cap);
    if (buf == NULL) {
        return false;
    }
    size_t len = 0;
    if (!parked_ledger_serialize(ledger, buf, cap, &len)) {
        free(buf);
        return false;
    }

    char temp_path[PATH_MAX];
    int written = snprintf(temp_path, sizeof(temp_path), "%s.tmp.%ld",
                           path, (long)getpid());
    if (written <= 0 || (size_t)written >= sizeof(temp_path)) {
        free(buf);
        return false;
    }
    int fd = open(temp_path,
                  O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
                  0600);
    if (fd < 0) {
        free(buf);
        return false;
    }
    bool ok = true;
    if (fchmod(fd, 0600) != 0) {
        ok = false;
    }
    size_t offset = 0;
    while (ok && offset < len) {
        ssize_t n = write(fd, buf + offset, len - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ok = false;
            break;
        }
        if (n == 0) {
            ok = false;
            break;
        }
        offset += (size_t)n;
    }
    if (close(fd) != 0) {
        ok = false;
    }
    free(buf);
    if (!ok) {
        (void)unlink(temp_path);
        return false;
    }
    if (rename(temp_path, path) != 0) {
        (void)unlink(temp_path);
        return false;
    }
    return true;
}

bool parked_ledger_load(ParkedLedger *ledger)
{
    if (ledger == NULL) {
        return false;
    }
    parked_ledger_init(ledger);
    char path[PATH_MAX];
    if (!resolve_parked_path(path, sizeof(path), false)) {
        return true;
    }
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return true;
        }
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != getuid()) {
        close(fd);
        return false;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size > 4u * 1024u * 1024u) {
        close(fd);
        return false;
    }
    size_t size = (size_t)st.st_size;
    char *buf = malloc(size + 1);
    if (buf == NULL) {
        close(fd);
        return false;
    }
    size_t offset = 0;
    while (offset < size) {
        ssize_t n = read(fd, buf + offset, size - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        offset += (size_t)n;
    }
    close(fd);
    buf[offset] = '\0';
    bool ok = parked_ledger_parse(ledger, buf, offset);
    if (!ok) {
        parked_ledger_init(ledger);
    }
    free(buf);
    return ok;
}
