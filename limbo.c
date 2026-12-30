#include "limbo.h"

#include <string.h>

void limbo_init(LimboList *list)
{
    if (list != NULL) {
        memset(list, 0, sizeof(*list));
    }
}

LimboEntry *limbo_find(LimboList *list, uint32_t window_id)
{
    if (list == NULL || window_id == 0) {
        return NULL;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (list->entries[i].window_id == window_id) {
            return &list->entries[i];
        }
    }
    return NULL;
}

const LimboEntry *limbo_find_const(const LimboList *list, uint32_t window_id)
{
    if (list == NULL || window_id == 0) {
        return NULL;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (list->entries[i].window_id == window_id) {
            return &list->entries[i];
        }
    }
    return NULL;
}

static bool limbo_reason_is_transient(LimboReason reason)
{
    return reason == LIMBO_TRANSIENT || reason == LIMBO_THROTTLED;
}

static size_t limbo_oldest_index(const LimboList *list, bool transient_only)
{
    size_t oldest = SIZE_MAX;
    double oldest_time = 0.0;
    for (size_t i = 0; i < list->count; i++) {
        const LimboEntry *entry = &list->entries[i];
        if (transient_only && !limbo_reason_is_transient(entry->reason)) {
            continue;
        }
        if (oldest == SIZE_MAX || entry->entered_at < oldest_time) {
            oldest = i;
            oldest_time = entry->entered_at;
        }
    }
    return oldest;
}

static void limbo_remove_at(LimboList *list, size_t index)
{
    if (list == NULL || index >= list->count) {
        return;
    }
    for (size_t i = index; i + 1 < list->count; i++) {
        list->entries[i] = list->entries[i + 1];
    }
    list->count--;
}

bool limbo_upsert(LimboList *list, const LimboEntry *entry)
{
    if (list == NULL || entry == NULL || entry->window_id == 0) {
        return false;
    }
    LimboEntry *existing = limbo_find(list, entry->window_id);
    if (existing != NULL) {
        *existing = *entry;
        return true;
    }
    if (list->count >= LIMBO_MAX) {
        size_t victim = limbo_oldest_index(list, true);
        if (victim == SIZE_MAX) {
            victim = limbo_oldest_index(list, false);
        }
        if (victim == SIZE_MAX) {
            return false;
        }
        limbo_remove_at(list, victim);
    }
    list->entries[list->count++] = *entry;
    return true;
}

bool limbo_take(LimboList *list, uint32_t window_id, LimboEntry *out)
{
    if (list == NULL || window_id == 0) {
        return false;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (list->entries[i].window_id == window_id) {
            if (out != NULL) {
                *out = list->entries[i];
            }
            limbo_remove_at(list, i);
            return true;
        }
    }
    return false;
}

bool limbo_remove(LimboList *list, uint32_t window_id)
{
    return limbo_take(list, window_id, NULL);
}

size_t limbo_remove_pid(LimboList *list, pid_t pid)
{
    if (list == NULL || pid <= 0) {
        return 0;
    }
    size_t removed = 0;
    size_t i = 0;
    while (i < list->count) {
        if (list->entries[i].pid == pid) {
            limbo_remove_at(list, i);
            removed++;
        } else {
            i++;
        }
    }
    return removed;
}

size_t limbo_prune_expired(LimboList *list, double now,
                           double transient_ttl_sec)
{
    if (list == NULL) {
        return 0;
    }
    size_t removed = 0;
    size_t i = 0;
    while (i < list->count) {
        const LimboEntry *entry = &list->entries[i];
        if (limbo_reason_is_transient(entry->reason) &&
            (now - entry->entered_at) > transient_ttl_sec) {
            limbo_remove_at(list, i);
            removed++;
        } else {
            i++;
        }
    }
    return removed;
}

void scratchpad_fsm_clear(ScratchpadOpState *state, int *retry_count,
                          bool *suspended)
{
    if (state != NULL) {
        *state = SP_OP_IDLE;
    }
    if (retry_count != NULL) {
        *retry_count = 0;
    }
    if (suspended != NULL) {
        *suspended = false;
    }
}

void scratchpad_fsm_request_show(ScratchpadOpState *state, int *retry_count)
{
    if (state != NULL) {
        *state = SP_OP_PENDING_SHOW;
    }
    if (retry_count != NULL) {
        *retry_count = 0;
    }
}

void scratchpad_fsm_request_park(ScratchpadOpState *state, int *retry_count)
{
    if (state != NULL) {
        *state = SP_OP_PENDING_PARK;
    }
    if (retry_count != NULL) {
        *retry_count = 0;
    }
}

void scratchpad_fsm_record_success(ScratchpadOpState *state, int *retry_count)
{
    if (state != NULL) {
        *state = SP_OP_IDLE;
    }
    if (retry_count != NULL) {
        *retry_count = 0;
    }
}

bool scratchpad_fsm_record_failure(ScratchpadOpState *state,
                                   int *retry_count)
{
    if (state == NULL || *state == SP_OP_IDLE) {
        return false;
    }
    if (retry_count != NULL && *retry_count < SCRATCHPAD_MAX_RETRIES) {
        (*retry_count)++;
    }
    int count = retry_count != NULL ? *retry_count : SCRATCHPAD_MAX_RETRIES;
    if (count >= SCRATCHPAD_MAX_RETRIES) {
        *state = SP_OP_IDLE;
        return false;
    }
    return true;
}

void scratchpad_fsm_suspend(ScratchpadOpState *state, int *retry_count,
                            bool *suspended)
{
    if (state != NULL) {
        *state = SP_OP_IDLE;
    }
    if (retry_count != NULL) {
        *retry_count = 0;
    }
    if (suspended != NULL) {
        *suspended = true;
    }
}

void scratchpad_fsm_resume(ScratchpadOpState *state, int *retry_count,
                           bool *suspended)
{
    if (state != NULL) {
        *state = SP_OP_IDLE;
    }
    if (retry_count != NULL) {
        *retry_count = 0;
    }
    if (suspended != NULL) {
        *suspended = false;
    }
}
