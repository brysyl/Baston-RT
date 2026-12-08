#include "bastion.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__QNXNTO__)
#include <pthread.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/resmgr.h>
#endif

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

bastion_result_t bastion_resource_manager_start(
    bastion_resource_manager_t *manager,
    const bastion_telemetry_t *telemetry,
    const bastion_watchdog_t *watchdog)
{
    if (manager == NULL || telemetry == NULL || telemetry->shared == NULL ||
        watchdog == NULL) {
        return BASTION_ERR_INVALID;
    }
#if defined(__QNXNTO__)
    extern bastion_result_t bastion_qnx_resmgr_start(
        bastion_resource_manager_t *,
        const bastion_telemetry_t *,
        const bastion_watchdog_t *);
    return bastion_qnx_resmgr_start(manager, telemetry, watchdog);
#else
    (void)manager;
    (void)telemetry;
    (void)watchdog;
    return BASTION_ERR_UNSUPPORTED;
#endif
}

void bastion_resource_manager_stop(bastion_resource_manager_t *manager)
{
#if defined(__QNXNTO__)
    extern void bastion_qnx_resmgr_stop(bastion_resource_manager_t *);
    bastion_qnx_resmgr_stop(manager);
#else
    (void)manager;
#endif
}

#if defined(__QNXNTO__)
typedef struct {
    dispatch_t *dispatch;
    pthread_t thread;
    iofunc_attr_t status_attr;
    iofunc_attr_t telemetry_attr;
    int status_id;
    int telemetry_id;
    _Atomic bool running;
    const bastion_telemetry_t *telemetry;
    const bastion_watchdog_t *watchdog;
} bastion_qnx_resmgr_state_t;

static bastion_qnx_resmgr_state_t qnx_resmgr_state;

static int qnx_status_contents(
    const bastion_qnx_resmgr_state_t *state, char *buffer, size_t capacity)
{
    const uint64_t faults = atomic_load_explicit(
        &state->watchdog->fault_count, memory_order_relaxed);
    const uint64_t safe_state = atomic_load_explicit(
        &state->watchdog->safe_state_requested, memory_order_acquire);
    const uint64_t samples = atomic_load_explicit(
        &state->watchdog->jitter_samples, memory_order_relaxed);
    const uint64_t min_us = samples == 0 ? 0 : atomic_load_explicit(
        &state->watchdog->jitter_min_us, memory_order_relaxed);
    const uint64_t max_us = atomic_load_explicit(
        &state->watchdog->jitter_max_us, memory_order_relaxed);
    const uint64_t total_us = atomic_load_explicit(
        &state->watchdog->jitter_total_us, memory_order_relaxed);
    const int written = snprintf(
        buffer, capacity,
        "state=%s\nworkers=%u\nfaults=%" PRIu64
        "\njitter_samples=%" PRIu64 "\njitter_min_us=%" PRIu64
        "\njitter_avg_us=%" PRIu64 "\njitter_max_us=%" PRIu64 "\n",
        safe_state != 0 ? "SAFE" : "RUNNING",
        state->watchdog->worker_count, faults, samples, min_us,
        samples == 0 ? 0 : total_us / samples, max_us);
    return written < 0 || (size_t)written >= capacity ? -1 : written;
}

static int qnx_telemetry_contents(
    const bastion_qnx_resmgr_state_t *state, char *buffer, size_t capacity)
{
    const bastion_shared_telemetry_t *shared = state->telemetry->shared;
    const uint64_t write_sequence = atomic_load_explicit(
        &shared->write_sequence, memory_order_acquire);
    const uint64_t read_sequence = atomic_load_explicit(
        &shared->read_sequence, memory_order_acquire);
    const uint64_t dropped = atomic_load_explicit(
        &shared->dropped_events, memory_order_relaxed);
    const int written = snprintf(
        buffer, capacity,
        "ring_write=%" PRIu64 "\nring_read=%" PRIu64
        "\nring_pending=%" PRIu64 "\nring_dropped=%" PRIu64 "\n",
        write_sequence, read_sequence, write_sequence - read_sequence, dropped);
    return written < 0 || (size_t)written >= capacity ? -1 : written;
}

static int qnx_resmgr_read(
    resmgr_context_t *context,
    io_read_t *message,
    RESMGR_OCB_T *ocb)
{
    const int verify = iofunc_read_verify(context, message, ocb, NULL);
    if (verify != EOK) {
        return verify;
    }
    if ((message->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }

    char contents[512];
    int content_length;
    if (ocb->attr == &qnx_resmgr_state.status_attr) {
        content_length = qnx_status_contents(
            &qnx_resmgr_state, contents, sizeof(contents));
    } else {
        content_length = qnx_telemetry_contents(
            &qnx_resmgr_state, contents, sizeof(contents));
    }
    if (content_length < 0) {
        return EOVERFLOW;
    }

    const size_t total = (size_t)content_length;
    if (ocb->offset < 0 || (uint64_t)ocb->offset >= total ||
        message->i.nbytes == 0) {
        _IO_SET_READ_NBYTES(context, 0);
        return _RESMGR_NPARTS(0);
    }

    const size_t offset = (size_t)ocb->offset;
    size_t bytes = (size_t)message->i.nbytes;
    if (bytes > total - offset) {
        bytes = total - offset;
    }
    memcpy((char *)&message->o + sizeof(message->o),
           contents + offset, bytes);
    ocb->offset += (off_t)bytes;
    _IO_SET_READ_NBYTES(context, bytes);
    return _RESMGR_PTR(context, &message->o, sizeof(message->o) + bytes);
}

static void *qnx_resmgr_dispatch(void *unused)
{
    (void)unused;
    dispatch_context_t *context =
        dispatch_context_alloc(qnx_resmgr_state.dispatch);
    if (context == NULL) {
        atomic_store_explicit(
            &qnx_resmgr_state.running, false, memory_order_release);
        return NULL;
    }
    while (atomic_load_explicit(
        &qnx_resmgr_state.running, memory_order_acquire)) {
        context = dispatch_block(context);
        if (context == NULL) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (dispatch_handler(context) == -1 && errno != EINTR) {
            break;
        }
    }
    dispatch_context_free(context);
    atomic_store_explicit(
        &qnx_resmgr_state.running, false, memory_order_release);
    return NULL;
}

bastion_result_t bastion_qnx_resmgr_start(
    bastion_resource_manager_t *manager,
    const bastion_telemetry_t *telemetry,
    const bastion_watchdog_t *watchdog)
{
    memset(&qnx_resmgr_state, 0, sizeof(qnx_resmgr_state));
    qnx_resmgr_state.status_id = -1;
    qnx_resmgr_state.telemetry_id = -1;
    qnx_resmgr_state.telemetry = telemetry;
    qnx_resmgr_state.watchdog = watchdog;
    qnx_resmgr_state.dispatch = dispatch_create(0);
    if (qnx_resmgr_state.dispatch == NULL) {
        return BASTION_ERR_SYSTEM;
    }

    resmgr_attr_t attributes;
    memset(&attributes, 0, sizeof(attributes));
    attributes.nparts_max = 1;
    attributes.msg_max_size = 1024;
    resmgr_connect_funcs_t connect_functions;
    resmgr_io_funcs_t io_functions;
    iofunc_func_init(
        _RESMGR_CONNECT_NFUNCS, &connect_functions,
        _RESMGR_IO_NFUNCS, &io_functions);
    io_functions.read = qnx_resmgr_read;
    iofunc_attr_init(
        &qnx_resmgr_state.status_attr, S_IFREG | 0444, NULL, NULL);
    iofunc_attr_init(
        &qnx_resmgr_state.telemetry_attr, S_IFREG | 0444, NULL, NULL);

    qnx_resmgr_state.status_id = resmgr_attach(
        qnx_resmgr_state.dispatch, &attributes, "/dev/bastion/status",
        _FTYPE_ANY, 0, &connect_functions, &io_functions,
        &qnx_resmgr_state.status_attr);
    if (qnx_resmgr_state.status_id == -1) {
        dispatch_destroy(qnx_resmgr_state.dispatch);
        qnx_resmgr_state.dispatch = NULL;
        return BASTION_ERR_SYSTEM;
    }
    qnx_resmgr_state.telemetry_id = resmgr_attach(
        qnx_resmgr_state.dispatch, &attributes, "/dev/bastion/telemetry",
        _FTYPE_ANY, 0, &connect_functions, &io_functions,
        &qnx_resmgr_state.telemetry_attr);
    if (qnx_resmgr_state.telemetry_id == -1) {
        (void)resmgr_detach(
            qnx_resmgr_state.dispatch, qnx_resmgr_state.status_id,
            _RESMGR_DETACH_ALL);
        dispatch_destroy(qnx_resmgr_state.dispatch);
        qnx_resmgr_state.dispatch = NULL;
        return BASTION_ERR_SYSTEM;
    }

    atomic_init(&qnx_resmgr_state.running, true);
    const int thread_status = pthread_create(
        &qnx_resmgr_state.thread, NULL, qnx_resmgr_dispatch, NULL);
    if (thread_status != 0) {
        atomic_store_explicit(
            &qnx_resmgr_state.running, false, memory_order_release);
        (void)resmgr_detach(
            qnx_resmgr_state.dispatch, qnx_resmgr_state.telemetry_id,
            _RESMGR_DETACH_ALL);
        (void)resmgr_detach(
            qnx_resmgr_state.dispatch, qnx_resmgr_state.status_id,
            _RESMGR_DETACH_ALL);
        dispatch_destroy(qnx_resmgr_state.dispatch);
        qnx_resmgr_state.dispatch = NULL;
        return BASTION_ERR_SYSTEM;
    }
    manager->implementation = &qnx_resmgr_state;
    return BASTION_OK;
}

void bastion_qnx_resmgr_stop(bastion_resource_manager_t *manager)
{
    if (manager == NULL || manager->implementation != &qnx_resmgr_state ||
        qnx_resmgr_state.dispatch == NULL) {
        return;
    }
    atomic_store_explicit(
        &qnx_resmgr_state.running, false, memory_order_release);
    (void)dispatch_unblock(qnx_resmgr_state.dispatch);
    (void)pthread_join(qnx_resmgr_state.thread, NULL);
    if (qnx_resmgr_state.telemetry_id >= 0) {
        (void)resmgr_detach(
            qnx_resmgr_state.dispatch, qnx_resmgr_state.telemetry_id,
            _RESMGR_DETACH_ALL);
    }
    if (qnx_resmgr_state.status_id >= 0) {
        (void)resmgr_detach(
            qnx_resmgr_state.dispatch, qnx_resmgr_state.status_id,
            _RESMGR_DETACH_ALL);
    }
    dispatch_destroy(qnx_resmgr_state.dispatch);
    qnx_resmgr_state.dispatch = NULL;
    manager->implementation = NULL;
}
#endif
