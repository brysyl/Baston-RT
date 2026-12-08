#include "bastion.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static bool telemetry_arguments_valid(
    const bastion_telemetry_t *telemetry, const char *name)
{
    return telemetry != NULL && name != NULL && name[0] == '/' &&
           name[1] != '\0' && strnlen(name, BASTION_SHM_NAME_LENGTH) <
                                   BASTION_SHM_NAME_LENGTH;
}

static bool atomics_are_lock_free(bastion_shared_telemetry_t *shared)
{
    if (!atomic_is_lock_free(&shared->write_sequence) ||
        !atomic_is_lock_free(&shared->read_sequence) ||
        !atomic_is_lock_free(&shared->dropped_events) ||
        !atomic_is_lock_free(&shared->heartbeats[0].heartbeat_ns) ||
        !atomic_is_lock_free(&shared->heartbeats[0].worker_id) ||
        !atomic_is_lock_free(&shared->heartbeats[0].state)) {
        return false;
    }
    return true;
}

bastion_result_t bastion_telemetry_create(
    bastion_telemetry_t *telemetry, const char *name)
{
    if (!telemetry_arguments_valid(telemetry, name)) {
        return BASTION_ERR_INVALID;
    }

    memset(telemetry, 0, sizeof(*telemetry));
    telemetry->fd = -1;

    const int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR,
                            S_IRUSR | S_IWUSR);
    if (fd == -1) {
        return BASTION_ERR_SYSTEM;
    }

    const size_t mapping_size = sizeof(bastion_shared_telemetry_t);
    if (ftruncate(fd, (off_t)mapping_size) == -1) {
        const int saved_errno = errno;
        (void)shm_unlink(name);
        (void)close(fd);
        errno = saved_errno;
        return BASTION_ERR_SYSTEM;
    }

    void *mapping = mmap(NULL, mapping_size, PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        const int saved_errno = errno;
        (void)shm_unlink(name);
        (void)close(fd);
        errno = saved_errno;
        return BASTION_ERR_SYSTEM;
    }

    bastion_shared_telemetry_t *shared = mapping;
    memset(shared, 0, mapping_size);
    shared->magic = BASTION_TELEMETRY_MAGIC;
    shared->version = BASTION_TELEMETRY_VERSION;
    shared->capacity = BASTION_TELEMETRY_CAPACITY;
    atomic_init(&shared->write_sequence, 0);
    atomic_init(&shared->read_sequence, 0);
    atomic_init(&shared->dropped_events, 0);
    for (size_t i = 0; i < BASTION_MAX_WORKERS; ++i) {
        atomic_init(&shared->heartbeats[i].heartbeat_ns, 0);
        atomic_init(&shared->heartbeats[i].worker_id, 0);
        atomic_init(&shared->heartbeats[i].state, BASTION_WORKER_FREE);
    }

    if (!atomics_are_lock_free(shared)) {
        (void)munmap(mapping, mapping_size);
        (void)shm_unlink(name);
        (void)close(fd);
        return BASTION_ERR_UNSUPPORTED;
    }

    telemetry->fd = fd;
    telemetry->owner = true;
    telemetry->shared = shared;
    telemetry->mapping_size = mapping_size;
    (void)memcpy(telemetry->name, name, strlen(name) + 1U);
    return BASTION_OK;
}

bastion_result_t bastion_telemetry_attach(
    bastion_telemetry_t *telemetry, const char *name)
{
    if (!telemetry_arguments_valid(telemetry, name)) {
        return BASTION_ERR_INVALID;
    }

    memset(telemetry, 0, sizeof(*telemetry));
    telemetry->fd = -1;
    const int fd = shm_open(name, O_RDWR, 0);
    if (fd == -1) {
        return BASTION_ERR_SYSTEM;
    }

    struct stat status;
    if (fstat(fd, &status) == -1) {
        const int saved_errno = errno;
        (void)close(fd);
        errno = saved_errno;
        return BASTION_ERR_SYSTEM;
    }
    if (status.st_size != (off_t)sizeof(bastion_shared_telemetry_t)) {
        (void)close(fd);
        return BASTION_ERR_UNSUPPORTED;
    }

    const size_t mapping_size = sizeof(bastion_shared_telemetry_t);
    void *mapping = mmap(NULL, mapping_size, PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) {
        const int saved_errno = errno;
        (void)close(fd);
        errno = saved_errno;
        return BASTION_ERR_SYSTEM;
    }

    bastion_shared_telemetry_t *shared = mapping;
    if (shared->magic != BASTION_TELEMETRY_MAGIC ||
        shared->version != BASTION_TELEMETRY_VERSION ||
        shared->capacity != BASTION_TELEMETRY_CAPACITY ||
        !atomics_are_lock_free(shared)) {
        (void)munmap(mapping, mapping_size);
        (void)close(fd);
        return BASTION_ERR_UNSUPPORTED;
    }

    telemetry->fd = fd;
    telemetry->shared = shared;
    telemetry->mapping_size = mapping_size;
    (void)memcpy(telemetry->name, name, strlen(name) + 1U);
    return BASTION_OK;
}

void bastion_telemetry_close(bastion_telemetry_t *telemetry)
{
    if (telemetry == NULL) {
        return;
    }
    if (telemetry->shared != NULL &&
        munmap(telemetry->shared, telemetry->mapping_size) == -1) {
        /* Cleanup is best-effort; callers cannot recover during teardown. */
    }
    if (telemetry->fd >= 0 && close(telemetry->fd) == -1) {
        /* Cleanup is best-effort; callers cannot recover during teardown. */
    }
    if (telemetry->owner && telemetry->name[0] != '\0' &&
        shm_unlink(telemetry->name) == -1 && errno != ENOENT) {
        /* Cleanup is best-effort; callers cannot recover during teardown. */
    }
    memset(telemetry, 0, sizeof(*telemetry));
    telemetry->fd = -1;
}

bastion_result_t bastion_telemetry_publish(
    bastion_telemetry_t *telemetry, const bastion_telemetry_event_t *event)
{
    if (telemetry == NULL || telemetry->shared == NULL || event == NULL) {
        return BASTION_ERR_INVALID;
    }

    bastion_shared_telemetry_t *shared = telemetry->shared;
    const uint64_t write_sequence =
        atomic_load_explicit(&shared->write_sequence, memory_order_relaxed);
    const uint64_t read_sequence =
        atomic_load_explicit(&shared->read_sequence, memory_order_acquire);
    if (write_sequence - read_sequence >= BASTION_TELEMETRY_CAPACITY) {
        (void)atomic_fetch_add_explicit(
            &shared->dropped_events, 1, memory_order_relaxed);
        return BASTION_ERR_FULL;
    }

    shared->events[write_sequence % BASTION_TELEMETRY_CAPACITY] = *event;
    atomic_store_explicit(
        &shared->write_sequence, write_sequence + 1U, memory_order_release);
    return BASTION_OK;
}

bastion_result_t bastion_telemetry_consume(
    bastion_telemetry_t *telemetry, bastion_telemetry_event_t *event)
{
    if (telemetry == NULL || telemetry->shared == NULL || event == NULL) {
        return BASTION_ERR_INVALID;
    }

    bastion_shared_telemetry_t *shared = telemetry->shared;
    const uint64_t read_sequence =
        atomic_load_explicit(&shared->read_sequence, memory_order_relaxed);
    const uint64_t write_sequence =
        atomic_load_explicit(&shared->write_sequence, memory_order_acquire);
    if (read_sequence == write_sequence) {
        return BASTION_ERR_EMPTY;
    }

    *event = shared->events[read_sequence % BASTION_TELEMETRY_CAPACITY];
    atomic_store_explicit(
        &shared->read_sequence, read_sequence + 1U, memory_order_release);
    return BASTION_OK;
}

bastion_result_t bastion_worker_heartbeat(
    bastion_telemetry_t *telemetry, uint32_t worker_id)
{
    if (telemetry == NULL || telemetry->shared == NULL || worker_id == 0 ||
        worker_id > BASTION_MAX_WORKERS) {
        return BASTION_ERR_INVALID;
    }

    bastion_heartbeat_slot_t *slot =
        &telemetry->shared->heartbeats[worker_id - 1U];
    if (atomic_load_explicit(&slot->worker_id, memory_order_acquire) !=
            worker_id ||
        atomic_load_explicit(&slot->state, memory_order_acquire) !=
            BASTION_WORKER_ACTIVE) {
        return BASTION_ERR_INVALID;
    }

    uint64_t now_ns = 0;
    if (bastion_clock_now_ns(&now_ns) != BASTION_OK) {
        return BASTION_ERR_SYSTEM;
    }
    atomic_store_explicit(
        &slot->heartbeat_ns, now_ns, memory_order_release);
    return BASTION_OK;
}

bastion_result_t bastion_telemetry_format_json(
    const bastion_telemetry_event_t *event, char *buffer, size_t buffer_size)
{
    if (event == NULL || buffer == NULL || buffer_size == 0) {
        return BASTION_ERR_INVALID;
    }
    const int written = snprintf(
        buffer, buffer_size,
        "{\"timestamp_ns\":%llu,\"worker_id\":%" PRIu32
        ",\"event_type\":%" PRIu32 ","
        "\"heartbeat_age_us\":%llu,\"jitter_us\":%llu}",
        (unsigned long long)event->timestamp_ns, event->worker_id,
        event->event_type, (unsigned long long)event->heartbeat_age_us,
        (unsigned long long)event->jitter_us);
    if (written < 0 || (size_t)written >= buffer_size) {
        return BASTION_ERR_LIMIT;
    }
    return BASTION_OK;
}
