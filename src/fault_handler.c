#include "bastion.h"

#include <signal.h>
#include <unistd.h>

static void fatal_signal_handler(int signal_number)
{
    static const char message[] =
        "Bastion-RT: fatal worker/process signal; exiting fail-fast\n";
    const ssize_t bytes_written =
        write(STDERR_FILENO, message, sizeof(message) - 1U);
    (void)bytes_written;
    _Exit(128 + signal_number);
}

bastion_result_t bastion_fault_install_handlers(void)
{
    struct sigaction action = {0};
    action.sa_handler = fatal_signal_handler;
    action.sa_flags = SA_RESETHAND;

    if (sigemptyset(&action.sa_mask) == -1 ||
        sigaction(SIGSEGV, &action, NULL) == -1 ||
        sigaction(SIGABRT, &action, NULL) == -1) {
        return BASTION_ERR_SYSTEM;
    }
    return BASTION_OK;
}

void bastion_fault_request_safe_state(
    bastion_watchdog_t *watchdog,
    uint32_t worker_id)
{
    (void)worker_id;
    if (watchdog == NULL) {
        return;
    }

    (void)atomic_fetch_add_explicit(
        &watchdog->fault_count, 1, memory_order_relaxed);
    atomic_store_explicit(
        &watchdog->safe_state_requested, 1, memory_order_release);
}
