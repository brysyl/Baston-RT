#include "bastion.h"

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <time.h>

#define BASTION_NANOSECONDS_PER_SECOND UINT64_C(1000000000)
#define BASTION_NANOSECONDS_PER_MICROSECOND UINT64_C(1000)

static uint64_t monotonic_time_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
        return 0;
    }
    return (uint64_t)now.tv_sec * BASTION_NANOSECONDS_PER_SECOND +
           (uint64_t)now.tv_nsec;
}

static void record_event(
    bastion_telemetry_t *telemetry,
    uint32_t worker_id,
    uint32_t event_type,
    uint64_t now_ns,
    uint64_t age_us,
    uint64_t jitter_us)
{
    const bastion_telemetry_event_t event = {
        .timestamp_ns = now_ns,
        .heartbeat_age_us = age_us,
        .jitter_us = jitter_us,
        .worker_id = worker_id,
        .event_type = event_type
    };
    (void)bastion_telemetry_publish(telemetry, &event);
}

bastion_result_t bastion_watchdog_init(bastion_watchdog_t *watchdog)
{
    if (watchdog == NULL) {
        return BASTION_ERR_INVALID;
    }

    atomic_init(&watchdog->safe_state_requested, 0);
    atomic_init(&watchdog->fault_count, 0);
    for (size_t i = 0; i < BASTION_MAX_WORKERS; ++i) {
        watchdog->workers[i].id = 0;
        watchdog->workers[i].name[0] = '\0';
        watchdog->workers[i].deadline_ns = 0;
        atomic_init(&watchdog->workers[i].heartbeat_ns, 0);
        atomic_init(&watchdog->workers[i].state, BASTION_WORKER_FREE);
    }
    for (size_t i = 0; i < 8U; ++i) {
        atomic_init(&watchdog->jitter_histogram[i], 0);
    }

    if (!atomic_is_lock_free(&watchdog->safe_state_requested) ||
        !atomic_is_lock_free(&watchdog->fault_count) ||
        !atomic_is_lock_free(&watchdog->workers[0].heartbeat_ns) ||
        !atomic_is_lock_free(&watchdog->workers[0].state) ||
        !atomic_is_lock_free(&watchdog->jitter_histogram[0])) {
        return BASTION_ERR_UNSUPPORTED;
    }
    return BASTION_OK;
}

bastion_result_t bastion_watchdog_register(
    bastion_watchdog_t *watchdog,
    uint32_t worker_id,
    const char *name,
    pthread_t thread,
    uint64_t deadline_us)
{
    if (watchdog == NULL || name == NULL || name[0] == '\0' ||
        deadline_us == 0 ||
        deadline_us > UINT64_MAX / BASTION_NANOSECONDS_PER_MICROSECOND) {
        return BASTION_ERR_INVALID;
    }

    const size_t name_length = strnlen(name, BASTION_WORKER_NAME_LENGTH);
    if (name_length >= BASTION_WORKER_NAME_LENGTH) {
        return BASTION_ERR_INVALID;
    }

    for (size_t i = 0; i < BASTION_MAX_WORKERS; ++i) {
        const uint32_t state =
            atomic_load_explicit(&watchdog->workers[i].state, memory_order_acquire);
        if (state != BASTION_WORKER_FREE &&
            state != BASTION_WORKER_RESERVED &&
            watchdog->workers[i].id == worker_id) {
            return BASTION_ERR_INVALID;
        }
    }

    for (size_t i = 0; i < BASTION_MAX_WORKERS; ++i) {
        uint32_t expected = BASTION_WORKER_FREE;
        if (atomic_compare_exchange_strong_explicit(
                &watchdog->workers[i].state, &expected,
                BASTION_WORKER_RESERVED,
                memory_order_acq_rel, memory_order_acquire)) {
            const uint64_t now_ns = monotonic_time_ns();
            if (now_ns == 0) {
                atomic_store_explicit(
                    &watchdog->workers[i].state, BASTION_WORKER_FREE,
                    memory_order_release);
                return BASTION_ERR_SYSTEM;
            }

            bastion_worker_t *worker = &watchdog->workers[i];
            worker->id = worker_id;
            (void)memcpy(worker->name, name, name_length + 1U);
            worker->thread = thread;
            worker->deadline_ns =
                deadline_us * BASTION_NANOSECONDS_PER_MICROSECOND;
            atomic_store_explicit(
                &worker->heartbeat_ns, now_ns, memory_order_relaxed);
            atomic_store_explicit(
                &worker->state, BASTION_WORKER_ACTIVE, memory_order_release);
            return BASTION_OK;
        }
    }

    return BASTION_ERR_LIMIT;
}

bastion_result_t bastion_watchdog_heartbeat(
    bastion_watchdog_t *watchdog,
    uint32_t worker_id)
{
    if (watchdog == NULL) {
        return BASTION_ERR_INVALID;
    }
    const uint64_t now_ns = monotonic_time_ns();
    if (now_ns == 0) {
        return BASTION_ERR_SYSTEM;
    }

    for (size_t i = 0; i < BASTION_MAX_WORKERS; ++i) {
        bastion_worker_t *worker = &watchdog->workers[i];
        if (atomic_load_explicit(&worker->state, memory_order_acquire) ==
                BASTION_WORKER_ACTIVE &&
            worker->id == worker_id) {
            atomic_store_explicit(
                &worker->heartbeat_ns, now_ns, memory_order_release);
            return BASTION_OK;
        }
    }
    return BASTION_ERR_INVALID;
}

bastion_result_t bastion_watchdog_tick(
    bastion_watchdog_t *watchdog,
    bastion_telemetry_t *telemetry)
{
    if (watchdog == NULL || telemetry == NULL || telemetry->shared == NULL) {
        return BASTION_ERR_INVALID;
    }
    const uint64_t now_ns = monotonic_time_ns();
    if (now_ns == 0) {
        return BASTION_ERR_SYSTEM;
    }

    for (size_t i = 0; i < BASTION_MAX_WORKERS; ++i) {
        bastion_worker_t *worker = &watchdog->workers[i];
        if (atomic_load_explicit(&worker->state, memory_order_acquire) !=
            BASTION_WORKER_ACTIVE) {
            continue;
        }

        const int thread_status = pthread_kill(worker->thread, 0);
        if (thread_status == ESRCH) {
            atomic_store_explicit(
                &worker->state, BASTION_WORKER_EXITED, memory_order_release);
            bastion_fault_request_safe_state(watchdog, worker->id);
            record_event(telemetry, worker->id, BASTION_EVENT_THREAD_EXITED,
                         now_ns, 0, 0);
            continue;
        }
        if (thread_status != 0) {
            return BASTION_ERR_SYSTEM;
        }

        const uint64_t heartbeat_ns =
            atomic_load_explicit(&worker->heartbeat_ns, memory_order_acquire);
        if (heartbeat_ns == 0 || now_ns < heartbeat_ns) {
            return BASTION_ERR_SYSTEM;
        }

        const uint64_t age_ns = now_ns - heartbeat_ns;
        const uint64_t age_us =
            age_ns / BASTION_NANOSECONDS_PER_MICROSECOND;
        const uint64_t jitter_us = age_ns > worker->deadline_ns
            ? (age_ns - worker->deadline_ns) /
                  BASTION_NANOSECONDS_PER_MICROSECOND
            : 0;

        if (jitter_us > 0) {
            uint32_t expected = BASTION_WORKER_ACTIVE;
            if (atomic_compare_exchange_strong_explicit(
                    &worker->state, &expected, BASTION_WORKER_MISSED,
                    memory_order_acq_rel, memory_order_acquire)) {
                size_t bucket = 0;
                uint64_t threshold = 1;
                while (bucket < 7U && jitter_us > threshold) {
                    ++bucket;
                    threshold <<= 1U;
                }
                (void)atomic_fetch_add_explicit(
                    &watchdog->jitter_histogram[bucket], 1,
                    memory_order_relaxed);
                bastion_fault_request_safe_state(watchdog, worker->id);
                record_event(telemetry, worker->id,
                             BASTION_EVENT_DEADLINE_MISSED,
                             now_ns, age_us, jitter_us);
            }
        } else {
            record_event(telemetry, worker->id, BASTION_EVENT_HEARTBEAT,
                         now_ns, age_us, 0);
        }
    }
    return BASTION_OK;
}

bool bastion_watchdog_safe_state_requested(
    const bastion_watchdog_t *watchdog)
{
    return watchdog != NULL &&
           atomic_load_explicit(
               &watchdog->safe_state_requested, memory_order_acquire) != 0;
}
