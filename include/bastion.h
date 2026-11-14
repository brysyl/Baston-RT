#ifndef BASTION_H
#define BASTION_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BASTION_MAX_WORKERS 32U
#define BASTION_WORKER_NAME_LENGTH 32U
#define BASTION_TELEMETRY_CAPACITY 256U
#define BASTION_SHM_NAME_LENGTH 128U
#define BASTION_TELEMETRY_MAGIC UINT32_C(0x4253544E)
#define BASTION_TELEMETRY_VERSION 1U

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
    BASTION_WORKER_RESERVED = 1,
    BASTION_WORKER_ACTIVE = 2,
    BASTION_WORKER_MISSED = 3,
    BASTION_WORKER_EXITED = 4
} bastion_worker_state_t;

typedef enum {
    BASTION_EVENT_HEARTBEAT = 1,
    BASTION_EVENT_DEADLINE_MISSED = 2,
    BASTION_EVENT_THREAD_EXITED = 3
} bastion_event_type_t;

typedef struct {
    uint64_t timestamp_ns;
    uint64_t heartbeat_age_us;
    uint64_t jitter_us;
    uint32_t worker_id;
    uint32_t event_type;
} bastion_telemetry_event_t;

/*
 * The ring is SPSC: one producer and one consumer only. The atomics must be
 * lock-free and process-shared on the target platform; initialization checks
 * lock freedom but cannot certify a platform's shared-memory atomic ABI.
 */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t capacity;
    uint32_t reserved;
    _Atomic uint64_t write_sequence;
    _Atomic uint64_t read_sequence;
    _Atomic uint64_t dropped_events;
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
    char name[BASTION_WORKER_NAME_LENGTH];
    pthread_t thread;
    uint64_t deadline_ns;
    _Atomic uint64_t heartbeat_ns;
    _Atomic uint32_t state;
} bastion_worker_t;

typedef struct {
    bastion_worker_t workers[BASTION_MAX_WORKERS];
    _Atomic uint32_t safe_state_requested;
    _Atomic uint64_t fault_count;
    _Atomic uint64_t jitter_histogram[8];
} bastion_watchdog_t;

/* Telemetry shared-memory lifecycle and SPSC queue operations. */
bastion_result_t bastion_telemetry_create(
    bastion_telemetry_t *telemetry,
    const char *name);
bastion_result_t bastion_telemetry_attach(
    bastion_telemetry_t *telemetry,
    const char *name);
void bastion_telemetry_close(bastion_telemetry_t *telemetry);
bastion_result_t bastion_telemetry_publish(
    bastion_telemetry_t *telemetry,
    const bastion_telemetry_event_t *event);
bastion_result_t bastion_telemetry_consume(
    bastion_telemetry_t *telemetry,
    bastion_telemetry_event_t *event);

/* Registration is intended for setup/worker startup, not the polling loop. */
bastion_result_t bastion_watchdog_init(bastion_watchdog_t *watchdog);
bastion_result_t bastion_watchdog_register(
    bastion_watchdog_t *watchdog,
    uint32_t worker_id,
    const char *name,
    pthread_t thread,
    uint64_t deadline_us);
bastion_result_t bastion_watchdog_heartbeat(
    bastion_watchdog_t *watchdog,
    uint32_t worker_id);
bastion_result_t bastion_watchdog_tick(
    bastion_watchdog_t *watchdog,
    bastion_telemetry_t *telemetry);
bool bastion_watchdog_safe_state_requested(
    const bastion_watchdog_t *watchdog);

/* Fatal synchronous faults are reported and terminate the process safely. */
bastion_result_t bastion_fault_install_handlers(void);
void bastion_fault_request_safe_state(
    bastion_watchdog_t *watchdog,
    uint32_t worker_id);

#ifdef __cplusplus
}
#endif

#endif
