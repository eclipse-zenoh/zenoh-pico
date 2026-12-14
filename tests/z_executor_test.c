//
// Copyright (c) 2026 ZettaScale Technology
//
// This program and the accompanying materials are made available under the
// terms of the Eclipse Public License 2.0 which is available at
// http://www.eclipse.org/legal/epl-2.0, or the Apache License, Version 2.0
// which is available at https://www.apache.org/licenses/LICENSE-2.0.
//
// SPDX-License-Identifier: EPL-2.0 OR Apache-2.0
//
// Contributors:
//   ZettaScale Zenoh Team, <zenoh@zettascale.tech>
//

#include <stddef.h>
#include <stdio.h>

#include "zenoh-pico/runtime/executor.h"
#include "zenoh-pico/system/platform.h"

#undef NDEBUG
#include <assert.h>

// ─── Helpers ────────────────────────────────────────────────────────────────

typedef struct {
    int call_count;
    bool destroyed;
} test_arg_t;

// Finishes immediately
static _z_fut_fn_result_t fn_finish(void *arg, _z_executor_t *ex) {
    (void)ex;
    test_arg_t *a = (test_arg_t *)arg;
    a->call_count++;
    return (_z_fut_fn_result_t){._status = _Z_FUT_STATUS_READY};
}

// Reschedules with a wake_up_time, finishes on second call
static _z_fut_fn_result_t fn_reschedule_timed(void *arg, _z_executor_t *ex) {
    (void)ex;
    test_arg_t *a = (test_arg_t *)arg;
    a->call_count++;
    if (a->call_count == 1) {
        z_clock_t wake = z_clock_now();
        z_clock_advance_ms(&wake, 500);  // wake up after 500ms
        return (_z_fut_fn_result_t){
            ._status = _Z_FUT_STATUS_SLEEPING,
            ._wake_up_time = wake,
        };
    }
    return (_z_fut_fn_result_t){._status = _Z_FUT_STATUS_READY};
}

// Sleeps once until the absolute time in `far_wake_arg_t`, finishes on second call
typedef struct {
    test_arg_t base;
    z_clock_t wake;
} far_wake_arg_t;

static _z_fut_fn_result_t fn_reschedule_far(void *arg, _z_executor_t *ex) {
    (void)ex;
    far_wake_arg_t *a = (far_wake_arg_t *)arg;
    a->base.call_count++;
    if (a->base.call_count == 1) {
        return (_z_fut_fn_result_t){._status = _Z_FUT_STATUS_SLEEPING, ._wake_up_time = a->wake};
    }
    return (_z_fut_fn_result_t){._status = _Z_FUT_STATUS_READY};
}

// Reschedules without wake_up_time (goes back to regular deque), finishes on second call
static _z_fut_fn_result_t fn_reschedule_deque(void *arg, _z_executor_t *ex) {
    (void)ex;
    test_arg_t *a = (test_arg_t *)arg;
    a->call_count++;
    if (a->call_count == 1) {
        return (_z_fut_fn_result_t){._status = _Z_FUT_STATUS_RUNNING};
    }
    return (_z_fut_fn_result_t){._status = _Z_FUT_STATUS_READY};
}

// Spawns a child future into the executor, then finishes
static _z_fut_fn_result_t fn_spawn_child(void *arg, _z_executor_t *ex) {
    test_arg_t *child_arg = (test_arg_t *)arg;
    _z_fut_t child = _z_fut_new(child_arg, fn_finish, NULL);
    _z_executor_spawn(ex, &child);
    return (_z_fut_fn_result_t){._status = _Z_FUT_STATUS_READY};
}

static void destroy_fn(void *arg) {
    test_arg_t *a = (test_arg_t *)arg;
    a->destroyed = true;
}

// Suspends on first call; caller must resume it externally; finishes on second call.
static _z_fut_fn_result_t fn_suspend_once(void *arg, _z_executor_t *ex) {
    (void)ex;
    test_arg_t *a = (test_arg_t *)arg;
    a->call_count++;
    if (a->call_count == 1) {
        return _z_fut_fn_result_suspend();
    }
    return _z_fut_fn_result_ready();
}

// Suspends indefinitely (never returns READY on its own).
static _z_fut_fn_result_t fn_suspend_forever(void *arg, _z_executor_t *ex) {
    (void)ex;
    test_arg_t *a = (test_arg_t *)arg;
    a->call_count++;
    return _z_fut_fn_result_suspend();
}

// Drain the executor until NO_TASKS or max_spins reached; return number of spins
static int drain(_z_executor_t *ex, int max_spins) {
    int spins = 0;
    while (spins++ < max_spins) {
        _z_executor_status_t r = _z_executor_spin(ex);
        if (r.status == _Z_EXECUTOR_STATE_NO_TASKS) break;
    }
    return spins;
}

// ─── Tests ───────────────────────────────────────────────────────────────────

// Spin on a freshly created executor returns NO_TASKS.
static void test_spin_empty(void) {
    printf("Test: spin on empty executor returns NO_TASKS\n");
    _z_executor_t ex = _z_executor_new();
    _z_executor_status_t r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_NO_TASKS);
    _z_executor_destroy(&ex);
}

// A future with a handle: status transitions RUNNING → READY.
static void test_spawn_with_handle_status_transitions(void) {
    printf("Test: future with handle transitions RUNNING -> READY\n");
    _z_executor_t ex = _z_executor_new();
    test_arg_t arg = {0};

    _z_fut_t fut = _z_fut_new(&arg, fn_finish, destroy_fn);

    _z_fut_handle_t h = _z_executor_spawn(&ex, &fut);
    assert(!_z_fut_handle_is_null(h));
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_RUNNING);

    drain(&ex, 10);
    assert(arg.call_count == 1);
    assert(arg.destroyed == true);
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_READY);

    _z_executor_destroy(&ex);
}

// A future returning SLEEPING is re-queued in the timed pqueue.
static void test_timed_reschedule(void) {
    printf("Test: timed reschedule re-queues in timed pqueue and eventually finishes\n");
    _z_executor_t ex = _z_executor_new();
    test_arg_t arg = {0};

    _z_fut_t fut = _z_fut_new(&arg, fn_reschedule_timed, destroy_fn);
    _z_fut_handle_t h = _z_executor_spawn(&ex, &fut);
    assert(!_z_fut_handle_is_null(h));

    // Before 1st spin: task is in the ready deque.
    assert(_z_executor_get_status(&ex).status == _Z_EXECUTOR_STATE_READY_TO_EXECUTE_TASK);
    // First spin: task runs once, reschedules with 500ms wake_up_time; nothing else is ready.
    _z_executor_status_t r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_SHOULD_WAIT);
    assert(arg.call_count == 1);
    assert(arg.destroyed == false);
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_SLEEPING);

    // Before 2nd spin: sleeping task is not yet due.
    assert(_z_executor_get_status(&ex).status == _Z_EXECUTOR_STATE_SHOULD_WAIT);
    r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_SHOULD_WAIT);
    z_clock_t now = z_clock_now();
    assert(zp_clock_elapsed_ms_since(&r.next_wake_up_time, &now) > 300);
    z_sleep_ms(100);
    assert(r.status == _Z_EXECUTOR_STATE_SHOULD_WAIT);
    assert(zp_clock_elapsed_ms_since(&r.next_wake_up_time, &now) > 200);

    z_sleep_ms(600);
    // After sleep: sleeping task is now due, reported as ready to execute.
    assert(_z_executor_get_status(&ex).status == _Z_EXECUTOR_STATE_READY_TO_EXECUTE_TASK);
    r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_NO_TASKS);
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_READY);

    assert(arg.call_count == 2);
    assert(arg.destroyed == true);

    r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_NO_TASKS);

    _z_executor_destroy(&ex);
}

// A wake-up time more than 2^32 ms past the epoch must survive the round trip through the
// executor's ms-since-epoch schedule: the task stays asleep and the reported next wake-up
// is still that far away (with a 32-bit wrap it would look due immediately).
static void test_far_wake_up_time(void) {
    printf("Test: wake-up time beyond 2^32 ms keeps the task asleep\n");
    _z_executor_t ex = _z_executor_new();
    far_wake_arg_t arg = {0};

    // 2^32 ms = 4294967 s + 296 ms; add a sub-second part on top.
    const unsigned long far_s = 4294967UL;
    const unsigned long far_ms = 296UL + 700UL;
    arg.wake = z_clock_now();
    z_clock_advance_s(&arg.wake, far_s);
    z_clock_advance_ms(&arg.wake, far_ms);

    _z_fut_t fut = _z_fut_new(&arg, fn_reschedule_far, destroy_fn);
    _z_fut_handle_t h = _z_executor_spawn(&ex, &fut);
    assert(!_z_fut_handle_is_null(h));

    _z_executor_status_t r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_SHOULD_WAIT);
    assert(arg.base.call_count == 1);
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_SLEEPING);

    // Still asleep, and the next wake-up is reported ~2^32 ms ahead (to within a second).
    assert(_z_executor_get_status(&ex).status == _Z_EXECUTOR_STATE_SHOULD_WAIT);
    z_clock_t now = z_clock_now();
    unsigned long ahead_s = zp_clock_elapsed_s_since(&r.next_wake_up_time, &now);
    assert(ahead_s >= far_s - 1 && ahead_s <= far_s + 1);
    // The sub-second part must not be lost: the wake-up is at most 1 ms before the requested time.
    assert(zp_clock_elapsed_ms_since(&arg.wake, &r.next_wake_up_time) <= 1);
    assert(zp_clock_elapsed_s_since(&r.next_wake_up_time, &arg.wake) == 0);

    r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_SHOULD_WAIT);
    assert(arg.base.call_count == 1);

    _z_executor_destroy(&ex);
    assert(arg.base.destroyed == true);
}

// A future returning RUNNING is re-queued in the regular deque.
static void test_deque_reschedule(void) {
    printf("Test: deque reschedule re-queues at back of deque and finishes on next spin\n");
    _z_executor_t ex = _z_executor_new();
    test_arg_t arg = {0};

    _z_fut_t fut = _z_fut_new(&arg, fn_reschedule_deque, destroy_fn);
    _z_fut_handle_t h = _z_executor_spawn(&ex, &fut);
    assert(!_z_fut_handle_is_null(h));

    // Before 1st spin: task is in the ready deque.
    assert(_z_executor_get_status(&ex).status == _Z_EXECUTOR_STATE_READY_TO_EXECUTE_TASK);
    // First spin: task runs, returns not-ready, pushed back to deque; deque is non-empty.
    _z_executor_status_t r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_READY_TO_EXECUTE_TASK);
    assert(arg.call_count == 1);
    assert(arg.destroyed == false);
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_RUNNING);

    // Before 2nd spin: re-enqueued task is in the ready deque.
    assert(_z_executor_get_status(&ex).status == _Z_EXECUTOR_STATE_READY_TO_EXECUTE_TASK);
    // Second spin: task runs again and finishes; nothing left.
    r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_NO_TASKS);
    assert(arg.call_count == 2);
    assert(arg.destroyed == true);
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_READY);

    r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_NO_TASKS);
    _z_executor_destroy(&ex);
}

// Cancelling a handle before spin: body never runs, destroy_fn still called.
static void test_cancel_before_spin(void) {
    printf("Test: cancel before spin prevents body; destroy_fn still called\n");
    _z_executor_t ex = _z_executor_new();
    test_arg_t arg = {0};

    _z_fut_t fut = _z_fut_new(&arg, fn_finish, destroy_fn);
    _z_fut_handle_t h = _z_executor_spawn(&ex, &fut);
    assert(!_z_fut_handle_is_null(h));
    _z_executor_cancel_fut(&ex, &h);
    assert(_z_executor_get_fut_status(&ex, &h) ==
           _Z_FUT_STATUS_READY);  // cancelled tasks are considered ready (not pending or running)

    drain(&ex, 10);
    assert(arg.call_count == 0);    // body never ran
    assert(arg.destroyed == true);  // destroy_fn still ran

    _z_executor_destroy(&ex);
}

// Cancelling after the task finishes is a safe no-op; status stays READY.
static void test_cancel_after_finish(void) {
    printf("Test: cancel on READY handle is a no-op\n");
    _z_executor_t ex = _z_executor_new();
    test_arg_t arg = {0};

    _z_fut_t fut = _z_fut_new(&arg, fn_finish, destroy_fn);
    _z_fut_handle_t h = _z_executor_spawn(&ex, &fut);
    assert(!_z_fut_handle_is_null(h));

    drain(&ex, 10);
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_READY);

    // Must not crash or corrupt status
    assert(!_z_executor_cancel_fut(&ex, &h));
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_READY);

    _z_executor_destroy(&ex);
}

// A task may spawn a child via the executor* passed to the fn.
static void test_task_spawns_child(void) {
    printf("Test: task can spawn a child future via executor pointer\n");
    _z_executor_t ex = _z_executor_new();
    test_arg_t child_arg = {0};

    _z_fut_t parent = _z_fut_new(&child_arg, fn_spawn_child, NULL);
    assert(!_z_fut_handle_is_null(_z_executor_spawn(&ex, &parent)));

    // First spin: parent runs, spawns child into executor
    _z_executor_spin(&ex);

    // Remaining spins: child runs
    drain(&ex, 10);
    assert(child_arg.call_count == 1);

    _z_executor_destroy(&ex);
}

// N independent tasks all complete when drained.
static void test_multiple_tasks(void) {
    printf("Test: multiple futures all complete\n");
    _z_executor_t ex = _z_executor_new();
    const int N = 8;
    test_arg_t args[8];

    for (int i = 0; i < N; i++) {
        args[i] = (test_arg_t){0};
        _z_fut_t fut = _z_fut_new(&args[i], fn_finish, destroy_fn);
        assert(!_z_fut_handle_is_null(_z_executor_spawn(&ex, &fut)));
    }

    drain(&ex, N * 4);

    for (int i = 0; i < N; i++) {
        assert(args[i].call_count == 1);
        assert(args[i].destroyed == true);
    }
    assert(_z_executor_spin(&ex).status == _Z_EXECUTOR_STATE_NO_TASKS);
    _z_executor_destroy(&ex);
}

// _z_executor_destroy calls destroy_fn on tasks that never ran.
static void test_destroy_drains_pending(void) {
    printf("Test: _z_executor_destroy calls destroy_fn on all pending futures\n");
    _z_executor_t ex = _z_executor_new();
    const int N = 4;
    test_arg_t args[4];

    for (int i = 0; i < N; i++) {
        args[i] = (test_arg_t){0};
        _z_fut_t fut = _z_fut_new(&args[i], fn_finish, destroy_fn);
        assert(!_z_fut_handle_is_null(_z_executor_spawn(&ex, &fut)));
    }

    // Destroy without any spinning
    _z_executor_destroy(&ex);

    for (int i = 0; i < N; i++) {
        assert(args[i].call_count == 0);    // body never ran
        assert(args[i].destroyed == true);  // destroy_fn called by deque teardown
    }
}

// ─── Tests: suspend / resume ─────────────────────────────────────────────────

// A task returning SUSPENDED is not run again until explicitly resumed.
static void test_suspend_and_resume(void) {
    printf("Test: suspended task is skipped until resumed\n");
    _z_executor_t ex = _z_executor_new();
    test_arg_t arg = {0};

    _z_fut_t fut = _z_fut_new(&arg, fn_suspend_once, destroy_fn);
    _z_fut_handle_t h = _z_executor_spawn(&ex, &fut);
    assert(!_z_fut_handle_is_null(h));

    // Before 1st spin: task is in the ready deque.
    assert(_z_executor_get_status(&ex).status == _Z_EXECUTOR_STATE_READY_TO_EXECUTE_TASK);
    // First spin: task runs and suspends — task is removed from ready/sleeping queues, nothing left.
    _z_executor_status_t r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_NO_TASKS);
    assert(arg.call_count == 1);
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_SUSPENDED);

    // Additional spins do nothing — task is still suspended.
    assert(_z_executor_get_status(&ex).status == _Z_EXECUTOR_STATE_NO_TASKS);
    r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_NO_TASKS);
    assert(arg.call_count == 1);  // body must not have run again

    // Resume: task becomes runnable again.
    assert(_z_executor_resume_suspended_fut(&ex, &h));
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_READY);

    // Before next spin: resumed task is in the ready deque.
    assert(_z_executor_get_status(&ex).status == _Z_EXECUTOR_STATE_READY_TO_EXECUTE_TASK);
    // Next spin: task runs and finishes; nothing left.
    r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_NO_TASKS);
    assert(arg.call_count == 2);
    assert(arg.destroyed == true);
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_READY);

    r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_NO_TASKS);

    _z_executor_destroy(&ex);
}

// Resuming a task that is not suspended is a safe no-op.
static void test_resume_non_suspended_is_noop(void) {
    printf("Test: resume on non-suspended task is a no-op\n");
    _z_executor_t ex = _z_executor_new();
    test_arg_t arg = {0};

    _z_fut_t fut = _z_fut_new(&arg, fn_finish, destroy_fn);
    _z_fut_handle_t h = _z_executor_spawn(&ex, &fut);
    assert(!_z_fut_handle_is_null(h));

    // Task is RUNNING (not yet executed), resume must be a no-op.
    assert(!_z_executor_resume_suspended_fut(&ex, &h));

    drain(&ex, 10);
    assert(arg.call_count == 1);

    // Task is now gone (READY); resume must be a no-op.
    assert(!_z_executor_resume_suspended_fut(&ex, &h));

    _z_executor_destroy(&ex);
}

// A suspended task can be cancelled; its destroy_fn is still called.
static void test_cancel_suspended(void) {
    printf("Test: cancel on suspended task calls destroy_fn\n");
    _z_executor_t ex = _z_executor_new();
    test_arg_t arg = {0};

    _z_fut_t fut = _z_fut_new(&arg, fn_suspend_forever, destroy_fn);
    _z_fut_handle_t h = _z_executor_spawn(&ex, &fut);
    assert(!_z_fut_handle_is_null(h));

    // Run once: task suspends.
    _z_executor_spin(&ex);
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_SUSPENDED);
    assert(arg.destroyed == false);

    // Cancel while suspended.
    assert(_z_executor_cancel_fut(&ex, &h));
    assert(arg.destroyed == true);
    assert(_z_executor_get_fut_status(&ex, &h) == _Z_FUT_STATUS_READY);

    // Executor is now empty.
    _z_executor_status_t r = _z_executor_spin(&ex);
    assert(r.status == _Z_EXECUTOR_STATE_NO_TASKS);

    _z_executor_destroy(&ex);
}

// Suspend does not starve other ready tasks: they run while one task is suspended.
static void test_other_tasks_run_while_suspended(void) {
    printf("Test: other tasks run while one task is suspended\n");
    _z_executor_t ex = _z_executor_new();
    test_arg_t suspended_arg = {0};
    test_arg_t other_arg = {0};

    _z_fut_t suspended_fut = _z_fut_new(&suspended_arg, fn_suspend_once, NULL);
    _z_fut_handle_t suspended_h = _z_executor_spawn(&ex, &suspended_fut);

    _z_fut_t other_fut = _z_fut_new(&other_arg, fn_finish, destroy_fn);
    _z_executor_spawn(&ex, &other_fut);

    // Spin until suspended task suspends: the other task should also get a turn.
    drain(&ex, 10);

    assert(suspended_arg.call_count == 1);
    assert(_z_executor_get_fut_status(&ex, &suspended_h) == _Z_FUT_STATUS_SUSPENDED);
    assert(other_arg.call_count == 1);  // other_fut must have run
    assert(other_arg.destroyed == true);

    _z_executor_resume_suspended_fut(&ex, &suspended_h);
    drain(&ex, 10);
    assert(suspended_arg.call_count == 2);

    _z_executor_destroy(&ex);
}

// destroy is called for suspended tasks that are still pending when executor is torn down.
static void test_destroy_cleans_up_suspended(void) {
    printf("Test: _z_executor_destroy calls destroy_fn on suspended futures\n");
    _z_executor_t ex = _z_executor_new();
    test_arg_t arg = {0};

    _z_fut_t fut = _z_fut_new(&arg, fn_suspend_forever, destroy_fn);
    _z_executor_spawn(&ex, &fut);

    _z_executor_spin(&ex);  // task suspends
    assert(arg.destroyed == false);

    _z_executor_destroy(&ex);
    assert(arg.destroyed == true);
}

// When the task pool is at capacity, spawn fails: the null handle is returned and
// the future's destroy_fn is still invoked so no resources leak.
static void test_spawn_fail_destroys_future(void) {
    printf("Test: spawn failure properly destroys the future\n");
    _z_executor_t ex = _z_executor_new();

    // Fill every slot in the hashmap without spinning so all remain occupied.
    // Keys 1..Z_RUNTIME_MAX_TASKS hash to distinct buckets (identity hash, no collisions).
    test_arg_t fill_args[Z_RUNTIME_MAX_TASKS];
    for (size_t i = 0; i < Z_RUNTIME_MAX_TASKS; i++) {
        fill_args[i] = (test_arg_t){0};
        _z_fut_t fut = _z_fut_new(&fill_args[i], fn_finish, NULL);
        _z_fut_handle_t h = _z_executor_spawn(&ex, &fut);
        assert(!_z_fut_handle_is_null(h));
    }

    // One more spawn must fail: the hashmap is at capacity.
    test_arg_t overflow_arg = {0};
    _z_fut_t overflow_fut = _z_fut_new(&overflow_arg, fn_finish, destroy_fn);
    _z_fut_handle_t h = _z_executor_spawn(&ex, &overflow_fut);

    assert(_z_fut_handle_is_null(h));        // spawn must signal failure via null handle
    assert(overflow_arg.destroyed == true);  // destroy_fn must be called — no leak
    assert(overflow_arg.call_count == 0);    // future body must never have run

    _z_executor_destroy(&ex);
}

// ─── main ────────────────────────────────────────────────────────────────────

int main(void) {
    test_spin_empty();
    test_spawn_with_handle_status_transitions();
    test_timed_reschedule();
    test_far_wake_up_time();
    test_deque_reschedule();
    test_cancel_before_spin();
    test_cancel_after_finish();
    test_task_spawns_child();
    test_multiple_tasks();
    test_destroy_drains_pending();
    test_suspend_and_resume();
    test_resume_non_suspended_is_noop();
    test_cancel_suspended();
    test_other_tasks_run_while_suspended();
    test_destroy_cleans_up_suspended();
    test_spawn_fail_destroys_future();
    printf("All executor tests passed.\n");
    return 0;
}
