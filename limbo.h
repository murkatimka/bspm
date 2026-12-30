#ifndef BSPM_LIMBO_H
#define BSPM_LIMBO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "park_geom.h"

#define LIMBO_MAX 256
#define LIMBO_TRANSIENT_TTL_SEC 120.0
#define SCRATCHPAD_MAX_RETRIES 5

typedef enum {
    LIMBO_APP_HIDDEN = 0,
    LIMBO_MINIMIZED,
    LIMBO_THROTTLED,
    LIMBO_TRANSIENT
} LimboReason;

typedef struct {
    uint32_t window_id;
    pid_t pid;
    uint64_t proc_start_sec;
    uint64_t proc_start_usec;
    int desktop_index;
    bool floating;
    bool was_hidden;
    bool has_saved_frame;
    ParkRect saved_frame;
    int scratchpad_slot;
    LimboReason reason;
    double entered_at;
} LimboEntry;

typedef struct {
    LimboEntry entries[LIMBO_MAX];
    size_t count;
} LimboList;

void limbo_init(LimboList *list);
LimboEntry *limbo_find(LimboList *list, uint32_t window_id);
const LimboEntry *limbo_find_const(const LimboList *list, uint32_t window_id);
bool limbo_upsert(LimboList *list, const LimboEntry *entry);
bool limbo_take(LimboList *list, uint32_t window_id, LimboEntry *out);
bool limbo_remove(LimboList *list, uint32_t window_id);
size_t limbo_remove_pid(LimboList *list, pid_t pid);
size_t limbo_prune_expired(LimboList *list, double now,
                           double transient_ttl_sec);

typedef enum {
    SP_OP_IDLE = 0,
    SP_OP_PENDING_SHOW,
    SP_OP_PENDING_PARK
} ScratchpadOpState;

void scratchpad_fsm_clear(ScratchpadOpState *state, int *retry_count,
                          bool *suspended);
void scratchpad_fsm_request_show(ScratchpadOpState *state, int *retry_count);
void scratchpad_fsm_request_park(ScratchpadOpState *state, int *retry_count);
void scratchpad_fsm_record_success(ScratchpadOpState *state, int *retry_count);
bool scratchpad_fsm_record_failure(ScratchpadOpState *state,
                                   int *retry_count);
void scratchpad_fsm_suspend(ScratchpadOpState *state, int *retry_count,
                            bool *suspended);
void scratchpad_fsm_resume(ScratchpadOpState *state, int *retry_count,
                           bool *suspended);

#endif /* BSPM_LIMBO_H */
