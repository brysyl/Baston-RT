#ifndef BASTION_H
#define BASTION_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BASTION_MAX_WORKERS 32U
#define BASTION_TELEMETRY_CAPACITY 256U
#define BASTION_SHM_NAME_LENGTH 128U
#define BASTION_TELEMETRY_MAGIC UINT32_C(0x4253544E)
#define BASTION_TELEMETRY_VERSION 2U
#define BASTION_JITTER_BUCKETS 8U

typedef enum {
    BASTION_OK = 0,
    BASTION_ERR_INVALID = -1,
    BASTION_ERR_SYSTEM = -2,
    BASTION_ERR_FULL = -3,
    BASTION_ERR_EMPTY = -4,
    BASTION_ERR_LIMIT = -5,
    BASTION_ERR_UNSUPPORTED = -6
} bastion_result_t;

typedef enum {
    BASTION_WORKER_FREE = 0,
    BASTION_WORKER_ACTIVE = 1,
    BASTION_WORKER_MISSED = 2,
    BASTION_WORKER_EXITED = 3,
    BASTION_WORKER_FAULTED = 4
} bastion_worker_state_t;

typedef enum {
    BASTION_EVENT_HEARTBEAT = 1,
    BASTION_EVENT_DEADLINE_MISSED = 2,
    BASTION_EVENT_WORKER_EXITED = 3,
    BASTION_EVENT_WORKER_FAULT = 4,
    BASTION_EVENT_WORKER_RESTARTED = 5
} bastion_event_type_t;

typedef struct {
    uint64_t timestamp_ns;
    uint64_t heartbeat_age_us;
    uint64_t jitter_us;
    uint32_t worker_id;
    uint32_t event_type;
} bastion_telemetry_event_t;

typedef struct {
    _Atomic uint64_t heartbeat_ns;
    _Atomic uint32_t worker_id;
    _Atomic uint32_t state;
} bastion_heartbeat_slot_t;

/*
 * SPSC telemetry ring: the supervisor is the sole producer and an exporter
 * is the sole consumer. Heartbeat slots are independent worker->supervisor
 * atomics. Verify lock-free process-shared atomic support on each target ABI.
 */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t capacity;
    uint32_t reserved;
    _Atomic uint64_t write_sequence;
    _Atomic uint64_t read_sequence;
    _Atomic uint64_t dropped_events;
    bastion_heartbeat_slot_t heartbeats[BASTION_MAX_WORKERS];
    bastion_telemetry_event_t events[BASTION_TELEMETRY_CAPACITY];
} bastion_shared_telemetry_t;

typedef struct {
    int fd;
    bool owner;
    bastion_shared_telemetry_t *shared;
    size_t mapping_size;
    char name[BASTION_SHM_NAME_LENGTH];
} bastion_telemetry_t;

typedef struct {
    uint32_t id;
    pid_t pid;
    uint64_t deadline_ns;
    uint64_t last_heartbeat_ns;
    uint64_t last_jitter_us;
    uint32_t restart_count;
    _Atomic uint32_t state;
} bastion_worker_t;

struct bastion_watchdog {
    bastion_worker_t workers[BASTION_MAX_WORKERS];
    _Atomic uint32_t safe_state_requested;
    _Atomic uint64_t fault_count;
    _Atomic uint64_t jitter_samples;
    _Atomic uint64_t jitter_min_us;
    _Atomic uint64_t jitter_max_us;
    _Atomic uint64_t jitter_total_us;
    _Atomic uint64_t jitter_histogram[BASTION_JITTER_BUCKETS];
    uint32_t worker_count;
};

typedef struct {
    uint64_t samples;
    uint64_t minimum_us;
    uint64_t maximum_us;
    uint64_t total_us;
    uint64_t histogram[BASTION_JITTER_BUCKETS];
} bastion_jitter_stats_t;

typedef struct {
    int channel_id;
    int connection_id;
    timer_t timer_id;
    bool initialized;
} bastion_native_runtime_t;

typedef struct {
    void *implementation;
} bastion_resource_manager_t;

typedef struct bastion_watchdog bastion_watchdog_t;

/* Monotonic time is nanoseconds from CLOCK_MONOTONIC or QNX ClockCycles. */
bastion_result_t bastion_clock_now_ns(uint64_t *now_ns);
bastion_result_t bastion_native_runtime_start(
    bastion_native_runtime_t *runtime, uint64_t tick_interval_ns);
bastion_result_t bastion_native_runtime_wait(
    bastion_native_runtime_t *runtime);
void bastion_native_runtime_stop(bastion_native_runtime_t *runtime);
bastion_result_t bastion_native_worker_connect(
    pid_t parent_pid, int channel_id, int *connection_id);
bastion_result_t bastion_native_worker_pulse(
    int connection_id, uint32_t worker_id);
void bastion_native_worker_disconnect(int connection_id);

/* Shared-memory telemetry lifecycle, heartbeat slots, and SPSC queue. */
bastion_result_t bastion_telemetry_create(
    bastion_telemetry_t *telemetry, const char *name);
bastion_result_t bastion_telemetry_attach(
    bastion_telemetry_t *telemetry, const char *name);
void bastion_telemetry_close(bastion_telemetry_t *telemetry);
bastion_result_t bastion_telemetry_publish(
    bastion_telemetry_t *telemetry, const bastion_telemetry_event_t *event);
bastion_result_t bastion_telemetry_consume(
    bastion_telemetry_t *telemetry, bastion_telemetry_event_t *event);
bastion_result_t bastion_worker_heartbeat(
    bastion_telemetry_t *telemetry, uint32_t worker_id);
bastion_result_t bastion_telemetry_format_json(
    const bastion_telemetry_event_t *event, char *buffer, size_t buffer_size);
bastion_result_t bastion_resource_manager_start(
    bastion_resource_manager_t *manager,
    const bastion_telemetry_t *telemetry,
    const bastion_watchdog_t *watchdog);
void bastion_resource_manager_stop(bastion_resource_manager_t *manager);

/* Parent-side process supervision; worker records are preallocated. */
bastion_result_t bastion_watchdog_init(bastion_watchdog_t *watchdog);
bastion_result_t bastion_watchdog_register_process(
    bastion_watchdog_t *watchdog,
    bastion_telemetry_t *telemetry,
    uint32_t worker_id,
    pid_t pid,
    uint64_t deadline_us,
    uint32_t restart_count);
bastion_result_t bastion_watchdog_tick(
    bastion_watchdog_t *watchdog, bastion_telemetry_t *telemetry);
bool bastion_watchdog_safe_state_requested(
    const bastion_watchdog_t *watchdog);
bastion_result_t bastion_watchdog_get_jitter_stats(
    const bastion_watchdog_t *watchdog, bastion_jitter_stats_t *stats);
void bastion_watchdog_record_restart(
    bastion_watchdog_t *watchdog,
    bastion_telemetry_t *telemetry,
    uint32_t worker_id,
    pid_t new_pid,
    uint32_t restart_count);

/* Fault containment is process-based; synchronous signal handlers only exit. */
bastion_result_t bastion_fault_install_worker_handlers(
    bastion_telemetry_t *telemetry, uint32_t worker_id);
bastion_result_t bastion_fault_terminate_process(
    pid_t pid, uint32_t grace_period_ms, int *wait_status);
bastion_result_t bastion_fault_reap_process(pid_t pid, int *wait_status);
void bastion_fault_request_safe_state(bastion_watchdog_t *watchdog);

#ifdef __cplusplus
}
#endif

#endif
