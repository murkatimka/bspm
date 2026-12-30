#include "limbo.h"

#include <stdio.h>
#include <string.h>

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

static LimboEntry make_entry(uint32_t wid, pid_t pid, int desktop,
                             LimboReason reason, double entered_at)
{
    LimboEntry e;
    memset(&e, 0, sizeof(e));
    e.window_id = wid;
    e.pid = pid;
    e.proc_start_sec = 1700000000ULL;
    e.proc_start_usec = 123456ULL;
    e.desktop_index = desktop;
    e.floating = (wid % 2u) == 0u;
    e.was_hidden = (wid % 3u) == 0u;
    e.has_saved_frame = true;
    e.saved_frame = (ParkRect){100.0, 200.0, 800.0, 600.0};
    e.scratchpad_slot = -1;
    e.reason = reason;
    e.entered_at = entered_at;
    return e;
}

static void test_upsert_find_take_remove(void)
{
    LimboList list;
    limbo_init(&list);
    CHECK(list.count == 0);
    CHECK(limbo_find(&list, 1) == NULL);
    CHECK(limbo_find_const(&list, 1) == NULL);
    CHECK(!limbo_remove(&list, 1));

    LimboEntry e1 = make_entry(1, 111, 2, LIMBO_MINIMIZED, 10.0);
    CHECK(limbo_upsert(&list, &e1));
    CHECK(list.count == 1);
    LimboEntry *found = limbo_find(&list, 1);
    CHECK(found != NULL);
    if (found != NULL) {
        CHECK(found->pid == 111);
        CHECK(found->desktop_index == 2);
        CHECK(found->reason == LIMBO_MINIMIZED);
        CHECK(found->scratchpad_slot == -1);
    }

    LimboEntry e1b = make_entry(1, 222, 5, LIMBO_APP_HIDDEN, 20.0);
    e1b.floating = false;
    e1b.scratchpad_slot = 3;
    CHECK(limbo_upsert(&list, &e1b));
    CHECK(list.count == 1);
    found = limbo_find(&list, 1);
    CHECK(found != NULL);
    if (found != NULL) {
        CHECK(found->pid == 222);
        CHECK(found->desktop_index == 5);
        CHECK(found->reason == LIMBO_APP_HIDDEN);
        CHECK(found->scratchpad_slot == 3);
        CHECK(!found->floating);
    }

    LimboEntry e2 = make_entry(2, 333, 0, LIMBO_TRANSIENT, 30.0);
    CHECK(limbo_upsert(&list, &e2));
    CHECK(list.count == 2);

    LimboEntry taken;
    memset(&taken, 0, sizeof(taken));
    CHECK(limbo_take(&list, 1, &taken));
    CHECK(taken.window_id == 1);
    CHECK(taken.pid == 222);
    CHECK(list.count == 1);
    CHECK(limbo_find(&list, 1) == NULL);
    CHECK(!limbo_take(&list, 1, &taken));

    CHECK(limbo_remove(&list, 2));
    CHECK(list.count == 0);
    CHECK(!limbo_remove(&list, 2));

    LimboEntry invalid = make_entry(0, 111, 0, LIMBO_TRANSIENT, 1.0);
    CHECK(!limbo_upsert(&list, &invalid));
    CHECK(!limbo_upsert(NULL, &e1));
    CHECK(!limbo_upsert(&list, NULL));
}

static void test_remove_pid(void)
{
    LimboList list;
    limbo_init(&list);
    for (uint32_t i = 1; i <= 5; i++) {
        LimboEntry e = make_entry(i, (pid_t)(100 + (i % 2)), (int)(i % 9),
                                  LIMBO_MINIMIZED, (double)i);
        CHECK(limbo_upsert(&list, &e));
    }
    CHECK(list.count == 5);
    CHECK(limbo_remove_pid(&list, 101) == 3);
    CHECK(list.count == 2);
    CHECK(limbo_find(&list, 1) == NULL);
    CHECK(limbo_find(&list, 3) == NULL);
    CHECK(limbo_find(&list, 5) == NULL);
    CHECK(limbo_find(&list, 2) != NULL);
    CHECK(limbo_find(&list, 4) != NULL);
    CHECK(limbo_remove_pid(&list, 101) == 0);
    CHECK(limbo_remove_pid(&list, 0) == 0);
    CHECK(limbo_remove_pid(list.count > 0 ? &list : NULL, 101) == 0);
}

static void test_capacity_eviction_order(void)
{
    LimboList list;
    limbo_init(&list);
    for (uint32_t i = 0; i < LIMBO_MAX; i++) {
        LimboReason reason = LIMBO_APP_HIDDEN;
        double entered = 200.0 + (double)i;
        if (i == 0) {
            reason = LIMBO_APP_HIDDEN;
            entered = 100.0;
        } else if (i == 1) {
            reason = LIMBO_MINIMIZED;
            entered = 101.0;
        } else if (i == 2) {
            reason = LIMBO_TRANSIENT;
            entered = 102.0;
        } else if (i == 3) {
            reason = LIMBO_THROTTLED;
            entered = 103.0;
        }
        LimboEntry e = make_entry(i + 1, (pid_t)(1000 + i), 0, reason,
                                  entered);
        CHECK(limbo_upsert(&list, &e));
    }
    CHECK(list.count == LIMBO_MAX);

    LimboEntry extra1 = make_entry(9001, 9001, 1, LIMBO_APP_HIDDEN, 500.0);
    CHECK(limbo_upsert(&list, &extra1));
    CHECK(list.count == LIMBO_MAX);
    CHECK(limbo_find(&list, 3) == NULL);   /* oldest transient/throttled */
    CHECK(limbo_find(&list, 1) != NULL);   /* app-hidden preserved */
    CHECK(limbo_find(&list, 2) != NULL);   /* minimized preserved */
    CHECK(limbo_find(&list, 9001) != NULL);

    LimboEntry extra2 = make_entry(9002, 9002, 1, LIMBO_APP_HIDDEN, 501.0);
    CHECK(limbo_upsert(&list, &extra2));
    CHECK(list.count == LIMBO_MAX);
    CHECK(limbo_find(&list, 4) == NULL);   /* next oldest throttled */
    CHECK(limbo_find(&list, 1) != NULL);
    CHECK(limbo_find(&list, 2) != NULL);
    CHECK(limbo_find(&list, 9002) != NULL);

    LimboEntry extra3 = make_entry(9003, 9003, 1, LIMBO_APP_HIDDEN, 502.0);
    CHECK(limbo_upsert(&list, &extra3));
    CHECK(list.count == LIMBO_MAX);
    CHECK(limbo_find(&list, 1) == NULL);   /* oldest overall */
    CHECK(limbo_find(&list, 2) != NULL);
    CHECK(limbo_find(&list, 9003) != NULL);

    LimboEntry dedup = make_entry(2, 7777, 4, LIMBO_MINIMIZED, 999.0);
    CHECK(limbo_upsert(&list, &dedup));
    CHECK(list.count == LIMBO_MAX);
    LimboEntry *found = limbo_find(&list, 2);
    CHECK(found != NULL);
    if (found != NULL) {
        CHECK(found->pid == 7777);
        CHECK(found->desktop_index == 4);
    }
}

static void test_prune_expired(void)
{
    LimboList list;
    limbo_init(&list);
    LimboEntry e1 = make_entry(1, 10, 0, LIMBO_TRANSIENT, 100.0);
    LimboEntry e2 = make_entry(2, 20, 0, LIMBO_THROTTLED, 100.0);
    LimboEntry e3 = make_entry(3, 30, 0, LIMBO_APP_HIDDEN, 0.0);
    LimboEntry e4 = make_entry(4, 40, 0, LIMBO_MINIMIZED, 0.0);
    LimboEntry e5 = make_entry(5, 50, 0, LIMBO_TRANSIENT, 101.0);
    CHECK(limbo_upsert(&list, &e1));
    CHECK(limbo_upsert(&list, &e2));
    CHECK(limbo_upsert(&list, &e3));
    CHECK(limbo_upsert(&list, &e4));
    CHECK(limbo_upsert(&list, &e5));

    CHECK(limbo_prune_expired(&list, 221.0, 120.0) == 2);
    CHECK(list.count == 3);
    CHECK(limbo_find(&list, 1) == NULL);
    CHECK(limbo_find(&list, 2) == NULL);
    CHECK(limbo_find(&list, 3) != NULL);
    CHECK(limbo_find(&list, 4) != NULL);
    CHECK(limbo_find(&list, 5) != NULL);

    CHECK(limbo_prune_expired(&list, 1000.0, 120.0) == 1);
    CHECK(list.count == 2);
    CHECK(limbo_find(&list, 5) == NULL);
    CHECK(limbo_find(&list, 3) != NULL);
    CHECK(limbo_find(&list, 4) != NULL);
    CHECK(limbo_prune_expired(&list, 5000.0, 120.0) == 0);
    CHECK(list.count == 2);
}

static void test_scratchpad_fsm(void)
{
    ScratchpadOpState state = SP_OP_PENDING_SHOW;
    int retry_count = 3;
    bool suspended = true;
    scratchpad_fsm_clear(&state, &retry_count, &suspended);
    CHECK(state == SP_OP_IDLE);
    CHECK(retry_count == 0);
    CHECK(!suspended);

    scratchpad_fsm_request_show(&state, &retry_count);
    CHECK(state == SP_OP_PENDING_SHOW);
    CHECK(retry_count == 0);
    scratchpad_fsm_record_success(&state, &retry_count);
    CHECK(state == SP_OP_IDLE);
    CHECK(retry_count == 0);

    scratchpad_fsm_request_show(&state, &retry_count);
    for (int i = 1; i < SCRATCHPAD_MAX_RETRIES; i++) {
        CHECK(scratchpad_fsm_record_failure(&state, &retry_count));
        CHECK(state == SP_OP_PENDING_SHOW);
        CHECK(retry_count == i);
    }
    CHECK(!scratchpad_fsm_record_failure(&state, &retry_count));
    CHECK(state == SP_OP_IDLE);
    CHECK(retry_count == SCRATCHPAD_MAX_RETRIES);
    CHECK(!scratchpad_fsm_record_failure(&state, &retry_count));
    CHECK(state == SP_OP_IDLE);
    CHECK(retry_count == SCRATCHPAD_MAX_RETRIES);

    scratchpad_fsm_request_park(&state, &retry_count);
    CHECK(state == SP_OP_PENDING_PARK);
    CHECK(retry_count == 0);
    CHECK(scratchpad_fsm_record_failure(&state, &retry_count));
    CHECK(state == SP_OP_PENDING_PARK);
    CHECK(retry_count == 1);
    CHECK(scratchpad_fsm_record_failure(&state, &retry_count));
    CHECK(state == SP_OP_PENDING_PARK);
    CHECK(retry_count == 2);
    scratchpad_fsm_record_success(&state, &retry_count);
    CHECK(state == SP_OP_IDLE);
    CHECK(retry_count == 0);

    scratchpad_fsm_request_show(&state, &retry_count);
    scratchpad_fsm_request_park(&state, &retry_count);
    CHECK(state == SP_OP_PENDING_PARK);
    CHECK(retry_count == 0);

    scratchpad_fsm_request_show(&state, &retry_count);
    scratchpad_fsm_suspend(&state, &retry_count, &suspended);
    CHECK(state == SP_OP_IDLE);
    CHECK(retry_count == 0);
    CHECK(suspended);
    scratchpad_fsm_resume(&state, &retry_count, &suspended);
    CHECK(state == SP_OP_IDLE);
    CHECK(retry_count == 0);
    CHECK(!suspended);

    scratchpad_fsm_request_park(&state, &retry_count);
    scratchpad_fsm_suspend(&state, &retry_count, &suspended);
    scratchpad_fsm_clear(&state, &retry_count, &suspended);
    CHECK(state == SP_OP_IDLE);
    CHECK(retry_count == 0);
    CHECK(!suspended);
}

int main(void)
{
    test_upsert_find_take_remove();
    test_remove_pid();
    test_capacity_eviction_order();
    test_prune_expired();
    test_scratchpad_fsm();
    if (failures != 0) {
        fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("All %d limbo checks passed\n", checks);
    return 0;
}
