#ifndef BSPM_RESTORE_FSM_H
#define BSPM_RESTORE_FSM_H

#include <stdbool.h>
#include <stddef.h>

#define RESTORE_WAIT_DISPLAY_MAX_SEC 15.0
#define RESTORE_CLAIM_QUIESCE_SEC 1.5
#define RESTORE_CLAIM_MAX_SEC 8.0

typedef enum {
    RESTORE_WAITING_DISPLAY = 0,
    RESTORE_CLAIMING,
    RESTORE_DONE
} RestorePhase;

typedef struct {
    RestorePhase phase;
    size_t total_saved;
    size_t claimed_count;
    bool initial_sync_done;
    double phase_entered_at;
    double last_claim_at;
    double wait_display_max_sec;
    double claim_quiesce_sec;
    double claim_max_sec;
} RestoreFsm;

void restore_fsm_init(RestoreFsm *fsm, size_t total_saved,
                      bool display_ready, double now);
bool restore_fsm_on_display_ready(RestoreFsm *fsm, double now);
bool restore_fsm_on_sync(RestoreFsm *fsm, size_t newly_claimed,
                         bool sync_succeeded, double now);
bool restore_fsm_tick(RestoreFsm *fsm, double now);
bool restore_fsm_next_deadline(const RestoreFsm *fsm, double *out_deadline);
void restore_fsm_force_done(RestoreFsm *fsm);
bool restore_fsm_is_claiming(const RestoreFsm *fsm);
bool restore_fsm_is_active(const RestoreFsm *fsm);
bool restore_fsm_allows_state_save(const RestoreFsm *fsm);

#endif /* BSPM_RESTORE_FSM_H */
