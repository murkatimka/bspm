#include "bspm_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void tracked_prune_stale(Daemon *daemon)
{
    size_t kept = 0;
    for (size_t i = 0; i < daemon->tracked_count; i++) {
        uint32_t window_id = daemon->tracked[i].window_id;
        if (find_node_anywhere(daemon, window_id, NULL) != NULL ||
            scratchpad_find_by_window_id(daemon, window_id) >= 0) {
            if (kept != i) {
                daemon->tracked[kept] = daemon->tracked[i];
            }
            kept++;
        }
    }
    daemon->tracked_count = kept;
}

void tracked_set(Daemon *daemon, uint32_t window_id, pid_t pid)
{
    for (size_t i = 0; i < daemon->tracked_count; i++) {
        if (daemon->tracked[i].window_id == window_id) {
            if (daemon->tracked[i].pid != pid) {
                daemon->tracked[i].pid = pid;
                daemon->tracked[i].has_cached_app_id = false;
                daemon->tracked[i].has_cached_title = false;
                daemon->tracked[i].app_id[0] = '\0';
                daemon->tracked[i].title[0] = '\0';
            }
            return;
        }
    }
    if (daemon->tracked_count == daemon->tracked_capacity) {
        tracked_prune_stale(daemon);
        if (daemon->tracked_count == daemon->tracked_capacity) {
            if (daemon->tracked_capacity >= MAX_TRACKED_TABLE) {
                fprintf(stderr, "bspm: tracked window table is full\n");
                return;
            }
            size_t new_capacity = daemon->tracked_capacity == 0
                                      ? 32
                                      : daemon->tracked_capacity * 2;
            if (new_capacity > MAX_TRACKED_TABLE) {
                new_capacity = MAX_TRACKED_TABLE;
            }
            TrackedWindow *grown =
                realloc(daemon->tracked, new_capacity * sizeof(*grown));
            if (grown == NULL) {
                fprintf(stderr, "bspm: failed to grow tracked window table\n");
                return;
            }
            daemon->tracked = grown;
            daemon->tracked_capacity = new_capacity;
        }
    }
    memset(&daemon->tracked[daemon->tracked_count], 0,
           sizeof(daemon->tracked[daemon->tracked_count]));
    daemon->tracked[daemon->tracked_count].window_id = window_id;
    daemon->tracked[daemon->tracked_count].pid = pid;
    daemon->tracked_count++;
}

bool tracked_copy_app_id_for_pid(const Daemon *daemon, pid_t pid, char *out, size_t cap)
{
    if (daemon == NULL || pid <= 0 || out == NULL || cap == 0) {
        return false;
    }
    for (size_t i = 0; i < daemon->tracked_count; i++) {
        const TrackedWindow *tw = &daemon->tracked[i];
        if (tw->pid == pid && tw->has_cached_app_id && tw->app_id[0] != '\0') {
            size_t len = strlen(tw->app_id);
            if (len >= cap) {
                len = cap - 1;
            }
            memcpy(out, tw->app_id, len);
            out[len] = '\0';
            return true;
        }
    }
    return false;
}

TrackedWindow *tracked_get(Daemon *daemon, uint32_t window_id)
{
    for (size_t i = 0; i < daemon->tracked_count; i++) {
        if (daemon->tracked[i].window_id == window_id) {
            return &daemon->tracked[i];
        }
    }
    return NULL;
}

bool tracked_get_pid(const Daemon *daemon, uint32_t window_id, pid_t *pid)
{
    for (size_t i = 0; i < daemon->tracked_count; i++) {
        if (daemon->tracked[i].window_id == window_id) {
            if (pid != NULL) {
                *pid = daemon->tracked[i].pid;
            }
            return true;
        }
    }
    return false;
}

void tracked_remove(Daemon *daemon, uint32_t window_id)
{
    for (size_t i = 0; i < daemon->tracked_count; i++) {
        if (daemon->tracked[i].window_id == window_id) {
            daemon->tracked[i] = daemon->tracked[daemon->tracked_count - 1];
            daemon->tracked_count--;
            return;
        }
    }
}

void tracked_cleanup(Daemon *daemon)
{
    free(daemon->tracked);
    daemon->tracked = NULL;
    daemon->tracked_count = 0;
    daemon->tracked_capacity = 0;
    daemon->ignored_count = 0;
}

static bool live_ids_contains(const uint32_t *ids, size_t count,
                              uint32_t window_id)
{
    for (size_t i = 0; i < count; i++) {
        if (ids[i] == window_id) {
            return true;
        }
    }
    return false;
}

bool ignored_cache_contains(const Daemon *daemon, uint32_t window_id)
{
    for (size_t i = 0; i < daemon->ignored_count; i++) {
        if (daemon->ignored_windows[i] == window_id) {
            return true;
        }
    }
    return false;
}

bool ignored_cache_add(Daemon *daemon, uint32_t window_id)
{
    if (ignored_cache_contains(daemon, window_id)) {
        return true;
    }
    if (daemon->ignored_count >= MAX_LIVE_WINDOWS) {
        fprintf(stderr, "bspm: ignored window cache is full\n");
        return false;
    }
    daemon->ignored_windows[daemon->ignored_count++] = window_id;
    return true;
}

void ignored_cache_clear(Daemon *daemon)
{
    daemon->ignored_count = 0;
}

void ignored_cache_prune(Daemon *daemon, const uint32_t *live_ids,
                         size_t live_count)
{
    size_t kept = 0;
    for (size_t i = 0; i < daemon->ignored_count; i++) {
        if (live_ids_contains(live_ids, live_count, daemon->ignored_windows[i])) {
            daemon->ignored_windows[kept++] = daemon->ignored_windows[i];
        }
    }
    daemon->ignored_count = kept;
}
