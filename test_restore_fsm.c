#include "restore_fsm.h"

#include <stdio.h>

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static void test_zero_saved(void)
{
    RestoreFsm f;
    restore_fsm_init(&f, 0, false, 100.0);
    CHECK(f.phase == RESTORE_DONE);
    CHECK(f.total_saved == 0);
    CHECK(f.claimed_count == 0);
    CHECK(!restore_fsm_is_active(&f));
    CHECK(!restore_fsm_is_claiming(&f));
    CHECK(restore_fsm_allows_state_save(&f));
    double deadline = 0.0;
    CHECK(!restore_fsm_next_deadline(&f, &deadline));
    CHECK(!restore_fsm_tick(&f, 200.0));
    CHECK(f.phase == RESTORE_DONE);

    restore_fsm_init(&f, 0, true, 50.0);
    CHECK(f.phase == RESTORE_DONE);
    CHECK(restore_fsm_allows_state_save(&f));
    CHECK(!restore_fsm_next_deadline(&f, &deadline));
}

static void test_display_ready_to_claim_to_done(void)
{
    RestoreFsm f;
    restore_fsm_init(&f, 2, false, 10.0);
    CHECK(f.phase == RESTORE_WAITING_DISPLAY);
    CHECK(restore_fsm_is_active(&f));
    CHECK(!restore_fsm_is_claiming(&f));
    CHECK(!restore_fsm_allows_state_save(&f));

    double deadline = 0.0;
    CHECK(restore_fsm_next_deadline(&f, &deadline));
    CHECK(deadline == 25.0);

    CHECK(restore_fsm_on_display_ready(&f, 12.0));
    CHECK(f.phase == RESTORE_CLAIMING);
    CHECK(f.phase_entered_at == 12.0);
    CHECK(f.last_claim_at == 12.0);
    CHECK(restore_fsm_is_claiming(&f));
    CHECK(restore_fsm_is_active(&f));
    CHECK(!restore_fsm_allows_state_save(&f));
    CHECK(!restore_fsm_on_display_ready(&f, 12.5));

    CHECK(restore_fsm_next_deadline(&f, &deadline));
    CHECK(deadline == 20.0);

    CHECK(!restore_fsm_on_sync(&f, 1, true, 12.5));
    CHECK(f.claimed_count == 1);
    CHECK(f.initial_sync_done);
    CHECK(f.last_claim_at == 12.5);
    CHECK(f.phase == RESTORE_CLAIMING);
    CHECK(restore_fsm_next_deadline(&f, &deadline));
    CHECK(deadline == 14.0);

    CHECK(restore_fsm_on_sync(&f, 1, true, 13.0));
    CHECK(f.phase == RESTORE_DONE);
    CHECK(f.claimed_count == 2);
    CHECK(f.last_claim_at == 13.0);
    CHECK(!restore_fsm_is_active(&f));
    CHECK(!restore_fsm_is_claiming(&f));
    CHECK(restore_fsm_allows_state_save(&f));
    CHECK(!restore_fsm_next_deadline(&f, &deadline));
    CHECK(!restore_fsm_on_sync(&f, 1, true, 13.5));
    CHECK(restore_fsm_tick(&f, 100.0) == false);

    restore_fsm_init(&f, 2, true, 40.0);
    CHECK(f.phase == RESTORE_CLAIMING);
    CHECK(restore_fsm_on_sync(&f, 10, true, 41.0));
    CHECK(f.phase == RESTORE_DONE);
    CHECK(f.claimed_count == 2);
    CHECK(f.last_claim_at == 41.0);
}

static void test_waiting_display_timeout(void)
{
    RestoreFsm f;
    restore_fsm_init(&f, 3, false, 100.0);
    CHECK(f.phase == RESTORE_WAITING_DISPLAY);
    double deadline = 0.0;
    CHECK(restore_fsm_next_deadline(&f, &deadline));
    CHECK(deadline == 115.0);

    CHECK(!restore_fsm_tick(&f, 114.999));
    CHECK(f.phase == RESTORE_WAITING_DISPLAY);
    CHECK(restore_fsm_tick(&f, 115.0));
    CHECK(f.phase == RESTORE_DONE);
    CHECK(restore_fsm_allows_state_save(&f));
    CHECK(!restore_fsm_next_deadline(&f, &deadline));
    CHECK(!restore_fsm_tick(&f, 116.0));
}

static void test_claim_quiescence_resets_on_claim(void)
{
    RestoreFsm f;
    restore_fsm_init(&f, 4, true, 50.0);
    CHECK(f.phase == RESTORE_CLAIMING);
    CHECK(!f.initial_sync_done);

    CHECK(!restore_fsm_on_sync(&f, 1, true, 51.0));
    CHECK(f.claimed_count == 1);
    CHECK(f.initial_sync_done);
    CHECK(f.last_claim_at == 51.0);
    double deadline = 0.0;
    CHECK(restore_fsm_next_deadline(&f, &deadline));
    CHECK(deadline == 52.5);
    CHECK(!restore_fsm_tick(&f, 52.4));

    CHECK(!restore_fsm_on_sync(&f, 1, true, 52.0));
    CHECK(f.claimed_count == 2);
    CHECK(f.last_claim_at == 52.0);
    CHECK(restore_fsm_next_deadline(&f, &deadline));
    CHECK(deadline == 53.5);
    CHECK(!restore_fsm_tick(&f, 52.5));
    CHECK(f.phase == RESTORE_CLAIMING);

    CHECK(!restore_fsm_tick(&f, 53.499));
    CHECK(f.phase == RESTORE_CLAIMING);
    CHECK(restore_fsm_tick(&f, 53.5));
    CHECK(f.phase == RESTORE_DONE);
}

static void test_failed_initial_sync_waits_for_max(void)
{
    RestoreFsm f;
    restore_fsm_init(&f, 3, true, 20.0);
    CHECK(f.phase == RESTORE_CLAIMING);

    CHECK(!restore_fsm_on_sync(&f, 1, false, 20.5));
    CHECK(f.claimed_count == 1);
    CHECK(!f.initial_sync_done);
    CHECK(f.last_claim_at == 20.5);

    double deadline = 0.0;
    CHECK(restore_fsm_next_deadline(&f, &deadline));
    CHECK(deadline == 28.0);
    CHECK(!restore_fsm_tick(&f, 22.0));
    CHECK(!restore_fsm_tick(&f, 27.999));
    CHECK(f.phase == RESTORE_CLAIMING);
    CHECK(restore_fsm_tick(&f, 28.0));
    CHECK(f.phase == RESTORE_DONE);
}

static void test_claim_hard_deadline_trickle(void)
{
    RestoreFsm f;
    restore_fsm_init(&f, 100, true, 10.0);
    CHECK(f.phase == RESTORE_CLAIMING);

    for (int i = 1; i <= 7; i++) {
        CHECK(!restore_fsm_on_sync(&f, 1, true, 10.0 + (double)i));
    }
    CHECK(!restore_fsm_on_sync(&f, 1, true, 17.95));
    CHECK(f.claimed_count == 8);
    CHECK(f.last_claim_at == 17.95);

    double deadline = 0.0;
    CHECK(restore_fsm_next_deadline(&f, &deadline));
    CHECK(deadline == 18.0);
    CHECK(!restore_fsm_tick(&f, 17.999));
    CHECK(f.phase == RESTORE_CLAIMING);
    CHECK(restore_fsm_tick(&f, 18.0));
    CHECK(f.phase == RESTORE_DONE);
    CHECK(f.claimed_count == 8);
}

static void test_next_deadline_exact(void)
{
    RestoreFsm f;
    restore_fsm_init(&f, 5, false, 5.0);
    f.wait_display_max_sec = 4.0;
    double deadline = 0.0;
    CHECK(restore_fsm_next_deadline(&f, &deadline));
    CHECK(deadline == 9.0);
    CHECK(restore_fsm_tick(&f, 9.0));

    restore_fsm_init(&f, 5, true, 5.0);
    f.claim_quiesce_sec = 2.0;
    f.claim_max_sec = 10.0;
    CHECK(restore_fsm_next_deadline(&f, &deadline));
    CHECK(deadline == 15.0);

    CHECK(!restore_fsm_on_sync(&f, 1, true, 5.5));
    CHECK(restore_fsm_next_deadline(&f, &deadline));
    CHECK(deadline == 7.5);

    CHECK(!restore_fsm_on_sync(&f, 1, true, 14.5));
    CHECK(restore_fsm_next_deadline(&f, &deadline));
    CHECK(deadline == 15.0);

    CHECK(!restore_fsm_next_deadline(&f, NULL));
    CHECK(!restore_fsm_next_deadline(NULL, &deadline));
}

static void test_force_done(void)
{
    RestoreFsm f;
    restore_fsm_init(&f, 2, false, 0.0);
    CHECK(f.phase == RESTORE_WAITING_DISPLAY);
    restore_fsm_force_done(&f);
    CHECK(f.phase == RESTORE_DONE);
    CHECK(!restore_fsm_is_active(&f));
    CHECK(!restore_fsm_is_claiming(&f));
    CHECK(restore_fsm_allows_state_save(&f));
    double deadline = 0.0;
    CHECK(!restore_fsm_next_deadline(&f, &deadline));

    restore_fsm_init(&f, 2, true, 0.0);
    CHECK(f.phase == RESTORE_CLAIMING);
    restore_fsm_force_done(&f);
    CHECK(f.phase == RESTORE_DONE);
    CHECK(!restore_fsm_is_active(&f));
    CHECK(!restore_fsm_is_claiming(&f));
    CHECK(restore_fsm_allows_state_save(&f));
    CHECK(!restore_fsm_tick(&f, 100.0));
}

int main(void)
{
    test_zero_saved();
    test_display_ready_to_claim_to_done();
    test_waiting_display_timeout();
    test_claim_quiescence_resets_on_claim();
    test_failed_initial_sync_waits_for_max();
    test_claim_hard_deadline_trickle();
    test_next_deadline_exact();
    test_force_done();
    if (failures != 0) {
        fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("All %d restore_fsm checks passed\n", checks);
    return 0;
}
