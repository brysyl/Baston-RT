#include "bastion.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_DEADLINE_US UINT64_C(100000)
#define TICK_INTERVAL_NS UINT64_C(1000000)
#define HEARTBEAT_INTERVAL_NS UINT64_C(10000000)
#define STRESS_STALL_AFTER UINT32_C(20)

typedef struct {
    bastion_watchdog_t *watchdog;
    uint32_t worker_id;
    const char *name;
    _Atomic uint32_t *stop_requested;
    bool stall;
} worker_arguments_t;

static volatile sig_atomic_t stop_requested = 0;

static void lifecycle_signal_handler(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static int install_lifecycle_handlers(void)
{
    struct sigaction action = {0};
    action.sa_handler = lifecycle_signal_handler;
    if (sigemptyset(&action.sa_mask) == -1 ||
        sigaction(SIGINT, &action, NULL) == -1 ||
        sigaction(SIGTERM, &action, NULL) == -1) {
        return -1;
    }
    return 0;
}

static int sleep_ns(uint64_t duration_ns)
{
    struct timespec remaining = {
        .tv_sec = (time_t)(duration_ns / UINT64_C(1000000000)),
        .tv_nsec = (long)(duration_ns % UINT64_C(1000000000))
    };
    while (nanosleep(&remaining, &remaining) == -1) {
        if (errno != EINTR) {
            return -1;
        }
    }
    return 0;
}

static void *worker_main(void *opaque)
{
    worker_arguments_t *arguments = opaque;
    if (bastion_watchdog_register(
            arguments->watchdog, arguments->worker_id, arguments->name,
            pthread_self(), DEFAULT_DEADLINE_US) != BASTION_OK) {
        (void)fprintf(stderr, "worker %s: registration failed\n",
                      arguments->name);
        return NULL;
    }

    uint32_t heartbeats = 0;
    while (atomic_load_explicit(
               arguments->stop_requested, memory_order_acquire) == 0) {
        if (!arguments->stall || heartbeats < STRESS_STALL_AFTER) {
            if (bastion_watchdog_heartbeat(
                    arguments->watchdog, arguments->worker_id) != BASTION_OK) {
                break;
            }
            ++heartbeats;
        }
        if (sleep_ns(HEARTBEAT_INTERVAL_NS) == -1) {
            (void)fprintf(stderr, "worker %s: nanosleep failed: %s\n",
                          arguments->name, strerror(errno));
            break;
        }
    }
    return NULL;
}

static void print_event(const bastion_telemetry_event_t *event)
{
    const char *type = "heartbeat";
    if (event->event_type == BASTION_EVENT_DEADLINE_MISSED) {
        type = "deadline-missed";
    } else if (event->event_type == BASTION_EVENT_THREAD_EXITED) {
        type = "thread-exited";
    }

    (void)printf("[%s] worker=%" PRIu32 " age=%" PRIu64
                 "us jitter=%" PRIu64 "us\n",
                 type, event->worker_id, event->heartbeat_age_us,
                 event->jitter_us);
}

static int parse_duration(const char *text, uint64_t *duration_seconds)
{
    if (text == NULL || duration_seconds == NULL || text[0] == '\0') {
        return -1;
    }

    char *end = NULL;
    errno = 0;
    const unsigned long long parsed = strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || parsed == 0 ||
        parsed > 86400ULL) {
        return -1;
    }
    *duration_seconds = (uint64_t)parsed;
    return 0;
}

static void print_usage(const char *program)
{
    (void)printf(
        "Usage: %s [--stress-test] [--duration SECONDS]\n"
        "  --stress-test     Run healthy and intentionally stalled workers\n"
        "  --duration SECONDS  Stop after this many seconds (1..86400)\n"
        "  --help            Show this help\n",
        program);
}

int main(int argc, char **argv)
{
    bool stress_test = false;
    uint64_t duration_seconds = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--stress-test") == 0) {
            stress_test = true;
        } else if (strcmp(argv[i], "--duration") == 0) {
            if (i + 1 >= argc ||
                parse_duration(argv[++i], &duration_seconds) == -1) {
                print_usage(argv[0]);
                return EXIT_FAILURE;
            }
        } else if (strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        } else {
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (install_lifecycle_handlers() == -1) {
        (void)fprintf(stderr, "signal handler setup failed: %s\n",
                      strerror(errno));
        return EXIT_FAILURE;
    }
    if (bastion_fault_install_handlers() != BASTION_OK) {
        (void)fprintf(stderr, "fatal signal handler setup failed: %s\n",
                      strerror(errno));
        return EXIT_FAILURE;
    }

    bastion_watchdog_t watchdog;
    if (bastion_watchdog_init(&watchdog) != BASTION_OK) {
        (void)fprintf(stderr, "watchdog initialization failed\n");
        return EXIT_FAILURE;
    }

    char telemetry_name[BASTION_SHM_NAME_LENGTH];
    const int name_length = snprintf(
        telemetry_name, sizeof(telemetry_name), "/bastion_rt_%ld",
        (long)getpid());
    if (name_length < 0 || (size_t)name_length >= sizeof(telemetry_name)) {
        (void)fprintf(stderr, "telemetry shared-memory name is too long\n");
        return EXIT_FAILURE;
    }

    bastion_telemetry_t telemetry;
    const bastion_result_t telemetry_result =
        bastion_telemetry_create(&telemetry, telemetry_name);
    if (telemetry_result != BASTION_OK) {
        (void)fprintf(stderr, "telemetry shared-memory setup failed: %s\n",
                      strerror(errno));
        return EXIT_FAILURE;
    }

    _Atomic uint32_t worker_stop;
    atomic_init(&worker_stop, 0);
    pthread_t workers[2];
    worker_arguments_t arguments[2] = {
        {&watchdog, 1, "healthy", &worker_stop, false},
        {&watchdog, 2, "stalled", &worker_stop, true}
    };
    const size_t worker_count = stress_test ? 2U : 1U;
    size_t started_workers = 0;

    pthread_attr_t attributes;
    int thread_status = pthread_attr_init(&attributes);
    if (thread_status == 0) {
        for (size_t i = 0; i < worker_count; ++i) {
            thread_status = pthread_create(
                &workers[i], &attributes, worker_main, &arguments[i]);
            if (thread_status != 0) {
                break;
            }
            ++started_workers;
        }
        const int destroy_status = pthread_attr_destroy(&attributes);
        if (thread_status == 0 && destroy_status != 0) {
            thread_status = destroy_status;
        }
    }
    if (thread_status != 0) {
        (void)fprintf(stderr, "worker thread setup failed: %s\n",
                      strerror(thread_status));
        atomic_store_explicit(&worker_stop, 1, memory_order_release);
        for (size_t i = 0; i < started_workers; ++i) {
            (void)pthread_join(workers[i], NULL);
        }
        bastion_telemetry_close(&telemetry);
        return EXIT_FAILURE;
    }

    (void)setvbuf(stdout, NULL, _IOLBF, 0);
    (void)printf("Bastion-RT running; telemetry shm=%s; "
                 "single SPSC consumer is this dashboard\n",
                 telemetry_name);

    const uint64_t start_time = (uint64_t)time(NULL);
    int exit_status = EXIT_SUCCESS;
    while (stop_requested == 0) {
        if (bastion_watchdog_tick(&watchdog, &telemetry) != BASTION_OK) {
            (void)fprintf(stderr, "watchdog tick failed\n");
            exit_status = EXIT_FAILURE;
            break;
        }

        bastion_telemetry_event_t event;
        while (bastion_telemetry_consume(&telemetry, &event) == BASTION_OK) {
            print_event(&event);
        }

        if (bastion_watchdog_safe_state_requested(&watchdog)) {
            const uint64_t faults = atomic_load_explicit(
                &watchdog.fault_count, memory_order_relaxed);
            (void)fprintf(stderr,
                          "SAFE-STATE REQUESTED: faults=%" PRIu64 "\n",
                          faults);
            break;
        }
        if (duration_seconds > 0 &&
            (uint64_t)time(NULL) - start_time >= duration_seconds) {
            break;
        }
        if (sleep_ns(TICK_INTERVAL_NS) == -1) {
            (void)fprintf(stderr, "monitor sleep failed: %s\n",
                          strerror(errno));
            exit_status = EXIT_FAILURE;
            break;
        }
    }

    atomic_store_explicit(&worker_stop, 1, memory_order_release);
    for (size_t i = 0; i < started_workers; ++i) {
        const int join_status = pthread_join(workers[i], NULL);
        if (join_status != 0) {
            (void)fprintf(stderr, "worker join failed: %s\n",
                          strerror(join_status));
            exit_status = EXIT_FAILURE;
        }
    }

    const uint64_t faults = atomic_load_explicit(
        &watchdog.fault_count, memory_order_relaxed);
    const uint64_t dropped = atomic_load_explicit(
        &telemetry.shared->dropped_events, memory_order_relaxed);
    (void)printf("Stopped: faults=%" PRIu64 " telemetry-dropped=%" PRIu64 "\n",
                 faults, dropped);
    bastion_telemetry_close(&telemetry);
    return exit_status;
}
