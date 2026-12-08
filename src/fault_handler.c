#include "bastion.h"

#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

static _Atomic(bastion_heartbeat_slot_t *) fault_slot = NULL;

static void worker_fatal_signal_handler(int signal_number)
{
    static const char message[] =
        "Bastion-RT worker: fatal signal; exiting isolated process\n";
    bastion_heartbeat_slot_t *slot =
        atomic_load_explicit(&fault_slot, memory_order_relaxed);
    if (slot != NULL) {
        atomic_store_explicit(
            &slot->state, BASTION_WORKER_FAULTED, memory_order_release);
    }
    const ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1U);
    (void)written;
    _Exit(128 + signal_number);
}

bastion_result_t bastion_fault_install_worker_handlers(
    bastion_telemetry_t *telemetry, uint32_t worker_id)
{
    if (telemetry == NULL || telemetry->shared == NULL || worker_id == 0 ||
        worker_id > BASTION_MAX_WORKERS) {
        return BASTION_ERR_INVALID;
    }

    bastion_heartbeat_slot_t *slot =
        &telemetry->shared->heartbeats[worker_id - 1U];
    if (!atomic_is_lock_free(&fault_slot) ||
        !atomic_is_lock_free(&slot->state)) {
        return BASTION_ERR_UNSUPPORTED;
    }
    atomic_store_explicit(&fault_slot, slot, memory_order_relaxed);

    struct sigaction action = {0};
    action.sa_handler = worker_fatal_signal_handler;
    action.sa_flags = SA_RESETHAND;
    if (sigemptyset(&action.sa_mask) == -1 ||
        sigaction(SIGSEGV, &action, NULL) == -1 ||
        sigaction(SIGABRT, &action, NULL) == -1) {
        atomic_store_explicit(&fault_slot, NULL, memory_order_relaxed);
        return BASTION_ERR_SYSTEM;
    }
    return BASTION_OK;
}

void bastion_fault_request_safe_state(bastion_watchdog_t *watchdog)
{
    if (watchdog == NULL) {
        return;
    }
    (void)atomic_fetch_add_explicit(
        &watchdog->fault_count, 1, memory_order_relaxed);
    atomic_store_explicit(
        &watchdog->safe_state_requested, 1, memory_order_release);
}

bastion_result_t bastion_fault_reap_process(pid_t pid, int *wait_status)
{
    if (pid <= 0 || wait_status == NULL) {
        return BASTION_ERR_INVALID;
    }
    for (;;) {
        const pid_t result = waitpid(pid, wait_status, WNOHANG);
        if (result == pid) {
            return BASTION_OK;
        }
        if (result == 0) {
            return BASTION_ERR_EMPTY;
        }
        if (errno != EINTR) {
            return BASTION_ERR_SYSTEM;
        }
    }
}

bastion_result_t bastion_fault_terminate_process(
    pid_t pid, uint32_t grace_period_ms, int *wait_status)
{
    if (pid <= 0 || wait_status == NULL) {
        return BASTION_ERR_INVALID;
    }

    if (kill(pid, SIGTERM) == -1 && errno != ESRCH) {
        return BASTION_ERR_SYSTEM;
    }

    const uint32_t poll_interval_ms = 1U;
    for (uint32_t elapsed_ms = 0; elapsed_ms < grace_period_ms;
         elapsed_ms += poll_interval_ms) {
        const bastion_result_t reap_result =
            bastion_fault_reap_process(pid, wait_status);
        if (reap_result == BASTION_OK) {
            return BASTION_OK;
        }
        if (reap_result != BASTION_ERR_EMPTY) {
            return reap_result;
        }
        const struct timespec delay = {
            .tv_sec = 0,
            .tv_nsec = 1000000L
        };
        if (nanosleep(&delay, NULL) == -1 && errno != EINTR) {
            return BASTION_ERR_SYSTEM;
        }
    }

    if (kill(pid, SIGKILL) == -1 && errno != ESRCH) {
        return BASTION_ERR_SYSTEM;
    }
    for (uint32_t elapsed_ms = 0; elapsed_ms < grace_period_ms;
         elapsed_ms += poll_interval_ms) {
        const bastion_result_t reap_result =
            bastion_fault_reap_process(pid, wait_status);
        if (reap_result == BASTION_OK) {
            return BASTION_OK;
        }
        if (reap_result != BASTION_ERR_EMPTY) {
            return reap_result;
        }
        const struct timespec delay = {
            .tv_sec = 0,
            .tv_nsec = 1000000L
        };
        if (nanosleep(&delay, NULL) == -1 && errno != EINTR) {
            return BASTION_ERR_SYSTEM;
        }
    }

    errno = ETIMEDOUT;
    return BASTION_ERR_SYSTEM;
}
