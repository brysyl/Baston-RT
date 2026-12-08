#include "bastion.h"

#include <errno.h>
#include <limits.h>
#include <string.h>
#include <time.h>

#if defined(__QNXNTO__)
#include <sys/neutrino.h>
#include <sys/syspage.h>
#endif

#define NS_PER_SECOND UINT64_C(1000000000)
#define NS_PER_US UINT64_C(1000)

bastion_result_t bastion_clock_now_ns(uint64_t *now_ns)
{
    if (now_ns == NULL) {
        return BASTION_ERR_INVALID;
    }

#if defined(__QNXNTO__)
    const uint64_t cycles_per_second =
        (uint64_t)SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    if (cycles_per_second == 0) {
        return BASTION_ERR_UNSUPPORTED;
    }
    const uint64_t cycles = ClockCycles();
    const uint64_t whole_seconds = cycles / cycles_per_second;
    const uint64_t remaining_cycles = cycles % cycles_per_second;
    if (whole_seconds > UINT64_MAX / NS_PER_SECOND) {
        return BASTION_ERR_LIMIT;
    }
    const uint64_t fraction_ns =
        (remaining_cycles * NS_PER_SECOND) / cycles_per_second;
    *now_ns = whole_seconds * NS_PER_SECOND + fraction_ns;
#else
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
        return BASTION_ERR_SYSTEM;
    }
    *now_ns = (uint64_t)now.tv_sec * NS_PER_SECOND + (uint64_t)now.tv_nsec;
#endif
    return BASTION_OK;
}

static void publish_event(
    bastion_telemetry_t *telemetry,
    uint32_t worker_id,
    bastion_event_type_t type,
    uint64_t now_ns,
    uint64_t age_us,
    uint64_t jitter_us)
{
    const bastion_telemetry_event_t event = {
        .timestamp_ns = now_ns,
        .heartbeat_age_us = age_us,
        .jitter_us = jitter_us,
        .worker_id = worker_id,
        .event_type = (uint32_t)type
    };
    (void)bastion_telemetry_publish(telemetry, &event);
}

bastion_result_t bastion_watchdog_init(bastion_watchdog_t *watchdog)
{
    if (watchdog == NULL) {
        return BASTION_ERR_INVALID;
    }
    watchdog->worker_count = 0;
    atomic_init(&watchdog->safe_state_requested, 0);
    atomic_init(&watchdog->fault_count, 0);
    atomic_init(&watchdog->jitter_samples, 0);
    atomic_init(&watchdog->jitter_min_us, UINT64_MAX);
    atomic_init(&watchdog->jitter_max_us, 0);
    atomic_init(&watchdog->jitter_total_us, 0);
    for (size_t i = 0; i < BASTION_MAX_WORKERS; ++i) {
        watchdog->workers[i].id = 0;
        watchdog->workers[i].pid = (pid_t)-1;
        watchdog->workers[i].deadline_ns = 0;
        watchdog->workers[i].last_heartbeat_ns = 0;
        watchdog->workers[i].last_jitter_us = 0;
        watchdog->workers[i].restart_count = 0;
        atomic_init(&watchdog->workers[i].state, BASTION_WORKER_FREE);
    }
    for (size_t i = 0; i < BASTION_JITTER_BUCKETS; ++i) {
        atomic_init(&watchdog->jitter_histogram[i], 0);
    }

    if (!atomic_is_lock_free(&watchdog->safe_state_requested) ||
        !atomic_is_lock_free(&watchdog->fault_count) ||
        !atomic_is_lock_free(&watchdog->jitter_samples) ||
        !atomic_is_lock_free(&watchdog->jitter_min_us) ||
        !atomic_is_lock_free(&watchdog->jitter_max_us) ||
        !atomic_is_lock_free(&watchdog->jitter_total_us) ||
        !atomic_is_lock_free(&watchdog->workers[0].state) ||
        !atomic_is_lock_free(&watchdog->jitter_histogram[0])) {
        return BASTION_ERR_UNSUPPORTED;
    }
    return BASTION_OK;
}

bastion_result_t bastion_watchdog_register_process(
    bastion_watchdog_t *watchdog,
    bastion_telemetry_t *telemetry,
    uint32_t worker_id,
    pid_t pid,
    uint64_t deadline_us,
    uint32_t restart_count)
{
    if (watchdog == NULL || telemetry == NULL || telemetry->shared == NULL ||
        worker_id == 0 || worker_id > BASTION_MAX_WORKERS || pid <= 0 ||
        deadline_us == 0 || deadline_us > UINT64_MAX / NS_PER_US) {
        return BASTION_ERR_INVALID;
    }
    if (watchdog->worker_count >= BASTION_MAX_WORKERS) {
        return BASTION_ERR_LIMIT;
    }

    const size_t slot_index = (size_t)worker_id - 1U;
    bastion_heartbeat_slot_t *slot =
        &telemetry->shared->heartbeats[slot_index];
    if (atomic_load_explicit(&slot->state, memory_order_acquire) ==
        BASTION_WORKER_ACTIVE) {
        return BASTION_ERR_INVALID;
    }

    uint64_t now_ns = 0;
    if (bastion_clock_now_ns(&now_ns) != BASTION_OK) {
        return BASTION_ERR_SYSTEM;
    }
    bastion_worker_t *worker = &watchdog->workers[slot_index];
    worker->id = worker_id;
    worker->pid = pid;
    worker->deadline_ns = deadline_us * NS_PER_US;
    worker->last_heartbeat_ns = now_ns;
    worker->last_jitter_us = 0;
    worker->restart_count = restart_count;
    atomic_store_explicit(
        &slot->worker_id, worker_id, memory_order_relaxed);
    atomic_store_explicit(
        &slot->heartbeat_ns, now_ns, memory_order_relaxed);
    atomic_store_explicit(
        &slot->state, BASTION_WORKER_ACTIVE, memory_order_release);
    atomic_store_explicit(
        &worker->state, BASTION_WORKER_ACTIVE, memory_order_release);
    if (watchdog->worker_count < worker_id) {
        watchdog->worker_count = worker_id;
    }
    return BASTION_OK;
}

static void record_deadline_miss(
    bastion_watchdog_t *watchdog,
    bastion_telemetry_t *telemetry,
    bastion_worker_t *worker,
    uint64_t now_ns,
    uint64_t elapsed_ns,
    uint64_t age_us)
{
    const uint64_t jitter_us =
        (elapsed_ns - worker->deadline_ns) / NS_PER_US;
    worker->last_jitter_us = jitter_us;
    size_t bucket = 0;
    uint64_t boundary = 1;
    while (bucket + 1U < BASTION_JITTER_BUCKETS && jitter_us > boundary) {
        ++bucket;
        boundary <<= 1U;
    }
    (void)atomic_fetch_add_explicit(
        &watchdog->jitter_histogram[bucket], 1, memory_order_relaxed);
    (void)atomic_fetch_add_explicit(
        &watchdog->jitter_samples, 1, memory_order_relaxed);
    (void)atomic_fetch_add_explicit(
        &watchdog->jitter_total_us, jitter_us, memory_order_relaxed);
    if (jitter_us < atomic_load_explicit(
                        &watchdog->jitter_min_us, memory_order_relaxed)) {
        atomic_store_explicit(
            &watchdog->jitter_min_us, jitter_us, memory_order_relaxed);
    }
    if (jitter_us > atomic_load_explicit(
                        &watchdog->jitter_max_us, memory_order_relaxed)) {
        atomic_store_explicit(
            &watchdog->jitter_max_us, jitter_us, memory_order_relaxed);
    }
    (void)atomic_fetch_add_explicit(
        &watchdog->fault_count, 1, memory_order_relaxed);
    atomic_store_explicit(
        &watchdog->safe_state_requested, 1, memory_order_release);
    atomic_store_explicit(
        &worker->state, BASTION_WORKER_MISSED, memory_order_release);
    atomic_store_explicit(
        &telemetry->shared->heartbeats[worker->id - 1U].state,
        BASTION_WORKER_MISSED, memory_order_release);
    publish_event(telemetry, worker->id, BASTION_EVENT_DEADLINE_MISSED,
                  now_ns, age_us, jitter_us);
}

bastion_result_t bastion_watchdog_tick(
    bastion_watchdog_t *watchdog, bastion_telemetry_t *telemetry)
{
    if (watchdog == NULL || telemetry == NULL || telemetry->shared == NULL) {
        return BASTION_ERR_INVALID;
    }
    uint64_t now_ns = 0;
    if (bastion_clock_now_ns(&now_ns) != BASTION_OK) {
        return BASTION_ERR_SYSTEM;
    }

    for (uint32_t i = 0; i < watchdog->worker_count; ++i) {
        bastion_worker_t *worker = &watchdog->workers[i];
        if (atomic_load_explicit(&worker->state, memory_order_acquire) !=
            BASTION_WORKER_ACTIVE) {
            continue;
        }

        const uint64_t heartbeat_ns = atomic_load_explicit(
            &telemetry->shared->heartbeats[worker->id - 1U].heartbeat_ns,
            memory_order_acquire);
        if (heartbeat_ns < worker->last_heartbeat_ns || heartbeat_ns == 0 ||
            heartbeat_ns > now_ns) {
            return BASTION_ERR_SYSTEM;
        }
        if (heartbeat_ns != worker->last_heartbeat_ns) {
            const uint64_t interval_ns =
                heartbeat_ns - worker->last_heartbeat_ns;
            if (interval_ns > worker->deadline_ns) {
                record_deadline_miss(
                    watchdog, telemetry, worker, now_ns, interval_ns,
                    interval_ns / NS_PER_US);
            } else {
                worker->last_heartbeat_ns = heartbeat_ns;
            }
            continue;
        }

        const uint64_t age_ns = now_ns - heartbeat_ns;
        if (age_ns > worker->deadline_ns) {
            const uint64_t age_us = age_ns / NS_PER_US;
            record_deadline_miss(
                watchdog, telemetry, worker, now_ns, age_ns, age_us);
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

bastion_result_t bastion_watchdog_get_jitter_stats(
    const bastion_watchdog_t *watchdog, bastion_jitter_stats_t *stats)
{
    if (watchdog == NULL || stats == NULL) {
        return BASTION_ERR_INVALID;
    }
    stats->samples = atomic_load_explicit(
        &watchdog->jitter_samples, memory_order_relaxed);
    stats->minimum_us = stats->samples == 0
        ? 0
        : atomic_load_explicit(&watchdog->jitter_min_us, memory_order_relaxed);
    stats->maximum_us = atomic_load_explicit(
        &watchdog->jitter_max_us, memory_order_relaxed);
    stats->total_us = atomic_load_explicit(
        &watchdog->jitter_total_us, memory_order_relaxed);
    for (size_t i = 0; i < BASTION_JITTER_BUCKETS; ++i) {
        stats->histogram[i] = atomic_load_explicit(
            &watchdog->jitter_histogram[i], memory_order_relaxed);
    }
    return BASTION_OK;
}

void bastion_watchdog_record_restart(
    bastion_watchdog_t *watchdog,
    bastion_telemetry_t *telemetry,
    uint32_t worker_id,
    pid_t new_pid,
    uint32_t restart_count)
{
    if (watchdog == NULL || telemetry == NULL || telemetry->shared == NULL ||
        worker_id == 0 || worker_id > watchdog->worker_count || new_pid <= 0) {
        return;
    }
    bastion_worker_t *worker = &watchdog->workers[worker_id - 1U];
    uint64_t now_ns = 0;
    if (bastion_clock_now_ns(&now_ns) != BASTION_OK) {
        bastion_fault_request_safe_state(watchdog);
        return;
    }
    worker->pid = new_pid;
    worker->restart_count = restart_count;
    worker->last_heartbeat_ns = now_ns;
    worker->last_jitter_us = 0;
    atomic_store_explicit(
        &telemetry->shared->heartbeats[worker_id - 1U].heartbeat_ns,
        now_ns, memory_order_relaxed);
    atomic_store_explicit(
        &telemetry->shared->heartbeats[worker_id - 1U].state,
        BASTION_WORKER_ACTIVE, memory_order_release);
    atomic_store_explicit(
        &worker->state, BASTION_WORKER_ACTIVE, memory_order_release);
    publish_event(telemetry, worker_id, BASTION_EVENT_WORKER_RESTARTED,
                  now_ns, 0, 0);
}
