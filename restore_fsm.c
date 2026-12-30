#include "restore_fsm.h"

void restore_fsm_init(RestoreFsm *fsm, size_t total_saved,
                      bool display_ready, double now)
{
    if (fsm == NULL) {
        return;
    }
    *fsm = (RestoreFsm){0};
    fsm->total_saved = total_saved;
    fsm->claimed_count = 0;
    fsm->initial_sync_done = false;
    fsm->phase_entered_at = now;
    fsm->last_claim_at = now;
    fsm->wait_display_max_sec = RESTORE_WAIT_DISPLAY_MAX_SEC;
    fsm->claim_quiesce_sec = RESTORE_CLAIM_QUIESCE_SEC;
    fsm->claim_max_sec = RESTORE_CLAIM_MAX_SEC;
    if (total_saved == 0) {
        fsm->phase = RESTORE_DONE;
    } else if (!display_ready) {
        fsm->phase = RESTORE_WAITING_DISPLAY;
    } else {
        fsm->phase = RESTORE_CLAIMING;
    }
}

bool restore_fsm_on_display_ready(RestoreFsm *fsm, double now)
{
    if (fsm == NULL || fsm->phase != RESTORE_WAITING_DISPLAY) {
        return false;
    }
    fsm->phase = RESTORE_CLAIMING;
    fsm->phase_entered_at = now;
    fsm->last_claim_at = now;
    return true;
}

bool restore_fsm_on_sync(RestoreFsm *fsm, size_t newly_claimed,
                         bool sync_succeeded, double now)
{
    if (fsm == NULL || fsm->phase != RESTORE_CLAIMING) {
        return false;
    }
    if (newly_claimed > 0) {
        size_t remaining = fsm->total_saved > fsm->claimed_count
                               ? fsm->total_saved - fsm->claimed_count
                               : 0;
        fsm->claimed_count +=
            newly_claimed >= remaining ? remaining : newly_claimed;
        fsm->last_claim_at = now;
    }
    if (sync_succeeded) {
        fsm->initial_sync_done = true;
    }
    if (fsm->claimed_count >= fsm->total_saved) {
        fsm->phase = RESTORE_DONE;
        return true;
    }
    return false;
}

bool restore_fsm_tick(RestoreFsm *fsm, double now)
{
    if (fsm == NULL || fsm->phase == RESTORE_DONE) {
        return false;
    }
    if (fsm->phase == RESTORE_WAITING_DISPLAY) {
        if ((now - fsm->phase_entered_at) >= fsm->wait_display_max_sec) {
            fsm->phase = RESTORE_DONE;
            return true;
        }
        return false;
    }
    if ((now - fsm->phase_entered_at) >= fsm->claim_max_sec ||
        (fsm->initial_sync_done &&
         (now - fsm->last_claim_at) >= fsm->claim_quiesce_sec)) {
        fsm->phase = RESTORE_DONE;
        return true;
    }
    return false;
}

bool restore_fsm_next_deadline(const RestoreFsm *fsm, double *out_deadline)
{
    if (fsm == NULL || out_deadline == NULL || fsm->phase == RESTORE_DONE) {
        return false;
    }
    if (fsm->phase == RESTORE_WAITING_DISPLAY) {
        *out_deadline = fsm->phase_entered_at + fsm->wait_display_max_sec;
        return true;
    }
    double max_deadline = fsm->phase_entered_at + fsm->claim_max_sec;
    double deadline = max_deadline;
    if (fsm->initial_sync_done) {
        double quiesce_deadline = fsm->last_claim_at + fsm->claim_quiesce_sec;
        if (quiesce_deadline < deadline) {
            deadline = quiesce_deadline;
        }
    }
    *out_deadline = deadline;
    return true;
}

void restore_fsm_force_done(RestoreFsm *fsm)
{
    if (fsm != NULL) {
        fsm->phase = RESTORE_DONE;
    }
}

bool restore_fsm_is_claiming(const RestoreFsm *fsm)
{
    return fsm != NULL && fsm->phase == RESTORE_CLAIMING;
}

bool restore_fsm_is_active(const RestoreFsm *fsm)
{
    return fsm != NULL && fsm->phase != RESTORE_DONE;
}

bool restore_fsm_allows_state_save(const RestoreFsm *fsm)
{
    return fsm != NULL && fsm->phase == RESTORE_DONE;
}
