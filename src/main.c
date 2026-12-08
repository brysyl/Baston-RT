#include "bastion.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

#define DEFAULT_DEADLINE_US UINT64_C(100000)
#define MAX_RESTARTS 1U
#define TERMINATION_GRACE_MS 100U
#define STRESS_DURATION_NS UINT64_C(2000000000)
#define MONITOR_INTERVAL_NS UINT64_C(1000000)

typedef struct {
    uint32_t id;
    pid_t pid;
    uint32_t restart_count;
    bool active;
    char initial_mode[8];
} supervised_worker_t;

typedef struct {
    uint64_t count;
    uint64_t minimum_us;
    uint64_t maximum_us;
    uint64_t total_us;
    uint64_t buckets[32];
} poll_latency_stats_t;

static volatile sig_atomic_t shutdown_requested = 0;

static void lifecycle_signal_handler(int signal_number)
{
    (void)signal_number;
    shutdown_requested = 1;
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

static void record_poll_latency(poll_latency_stats_t *stats, uint64_t elapsed_ns)
{
    uint64_t elapsed_us = (elapsed_ns + UINT64_C(999)) / UINT64_C(1000);
    if (elapsed_us == 0) {
        elapsed_us = 1;
    }
    if (stats->count == 0 || elapsed_us < stats->minimum_us) {
        stats->minimum_us = elapsed_us;
    }
    if (elapsed_us > stats->maximum_us) {
        stats->maximum_us = elapsed_us;
    }
    ++stats->count;
    stats->total_us += elapsed_us;

    size_t bucket = 0;
    uint64_t edge = 1;
    while (bucket + 1U < sizeof(stats->buckets) / sizeof(stats->buckets[0]) &&
           elapsed_us > edge) {
        ++bucket;
        edge <<= 1U;
    }
    ++stats->buckets[bucket];
}

static uint64_t poll_latency_p99_us(const poll_latency_stats_t *stats)
{
    if (stats->count == 0) {
        return 0;
    }
    const uint64_t target = (stats->count * 99U + 99U) / 100U;
    uint64_t cumulative = 0;
    for (size_t i = 0; i < sizeof(stats->buckets) / sizeof(stats->buckets[0]);
         ++i) {
        cumulative += stats->buckets[i];
        if (cumulative >= target) {
            return UINT64_C(1) << i;
        }
    }
    return stats->maximum_us;
}

static int parse_u64(const char *text, uint64_t *value)
{
    if (text == NULL || value == NULL || text[0] == '\0' ||
        text[0] == '-') {
        return -1;
    }
    errno = 0;
    char *end = NULL;
    const unsigned long long parsed = strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') {
        return -1;
    }
    *value = (uint64_t)parsed;
    return 0;
}

static int parse_mode(const char *text)
{
    return strcmp(text, "healthy") == 0 || strcmp(text, "hang") == 0 ||
                   strcmp(text, "jitter") == 0 || strcmp(text, "fault") == 0
               ? 0
               : -1;
}

static void print_usage(const char *program)
{
    (void)printf(
        "Usage: %s [--stress-test] [--workers N] [--deadline-us U] "
        "[--worker-mode MODE] [--json] [--duration SECONDS]\n"
        "  --stress-test       Run healthy, stalled, and faulting workers\n"
        "  --workers N         Worker processes, 1..32 (default 1; stress 4)\n"
        "  --deadline-us U     Heartbeat deadline in microseconds (default 100000)\n"
        "  --worker-mode MODE  healthy, jitter, hang, or fault\n"
        "  --json              Emit JSON-lines telemetry and summary\n"
        "  --duration SECONDS  Run duration; omit to run until stopped\n"
        "  --help              Show this help\n",
        program);
}

static int build_worker_path(
    const char *daemon_path, char *worker_path, size_t worker_path_size)
{
    if (daemon_path == NULL || worker_path == NULL || worker_path_size == 0) {
        return -1;
    }
    const char *slash = strrchr(daemon_path, '/');
    if (slash == NULL) {
        const int written =
            snprintf(worker_path, worker_path_size, "bastion_worker");
        return written < 0 || (size_t)written >= worker_path_size ? -1 : 0;
    }
    const size_t directory_length = (size_t)(slash - daemon_path) + 1U;
    const int written = snprintf(
        worker_path, worker_path_size, "%.*sbastion_worker",
        (int)directory_length, daemon_path);
    return written < 0 || (size_t)written >= worker_path_size ? -1 : 0;
}

static pid_t spawn_worker(
    const char *worker_path,
    const char *shm_name,
    uint32_t worker_id,
    const char *mode,
    uint64_t interval_us,
    int qnx_channel_id)
{
    char worker_id_text[16];
    char interval_text[32];
#if defined(__QNXNTO__)
    char channel_text[16];
#endif
    const int id_length =
        snprintf(worker_id_text, sizeof(worker_id_text), "%" PRIu32, worker_id);
    const int interval_length = snprintf(
        interval_text, sizeof(interval_text), "%" PRIu64, interval_us);
    if (id_length < 0 || (size_t)id_length >= sizeof(worker_id_text) ||
        interval_length < 0 ||
        (size_t)interval_length >= sizeof(interval_text)) {
        errno = EOVERFLOW;
        return (pid_t)-1;
    }
#if defined(__QNXNTO__)
    const int channel_length =
        snprintf(channel_text, sizeof(channel_text), "%d", qnx_channel_id);
    if (channel_length < 0 ||
        (size_t)channel_length >= sizeof(channel_text)) {
        errno = EOVERFLOW;
        return (pid_t)-1;
    }
#else
    (void)qnx_channel_id;
#endif

    const pid_t pid = fork();
    if (pid == -1) {
        return (pid_t)-1;
    }
    if (pid == 0) {
        execlp(worker_path, worker_path,
               "--shm", shm_name,
               "--id", worker_id_text,
               "--mode", mode,
               "--interval-us", interval_text,
#if defined(__QNXNTO__)
               "--qnx-chid", channel_text,
#endif
               (char *)NULL);
        _Exit(127);
    }
    return pid;
}

static void output_event(
    const bastion_telemetry_event_t *event, bool json_output)
{
    if (json_output) {
        char buffer[256];
        if (bastion_telemetry_format_json(
                event, buffer, sizeof(buffer)) == BASTION_OK) {
            (void)puts(buffer);
        }
        return;
    }

    const char *type = "heartbeat";
    if (event->event_type == BASTION_EVENT_DEADLINE_MISSED) {
        type = "deadline_missed";
    } else if (event->event_type == BASTION_EVENT_WORKER_EXITED) {
        type = "worker_exited";
    } else if (event->event_type == BASTION_EVENT_WORKER_FAULT) {
        type = "worker_fault";
    } else if (event->event_type == BASTION_EVENT_WORKER_RESTARTED) {
        type = "worker_restarted";
    }
    (void)printf("[%s] worker=%" PRIu32 " age=%" PRIu64
                 "us jitter=%" PRIu64 "us\n",
                 type, event->worker_id, event->heartbeat_age_us,
                 event->jitter_us);
}

static void drain_telemetry(
    bastion_telemetry_t *telemetry, bool json_output)
{
    bastion_telemetry_event_t event;
    while (bastion_telemetry_consume(telemetry, &event) == BASTION_OK) {
        output_event(&event, json_output);
    }
}

static int handle_worker_failure(
    supervised_worker_t *worker,
    bastion_watchdog_t *watchdog,
    bastion_telemetry_t *telemetry,
    const char *worker_path,
    uint64_t deadline_us,
    uint64_t interval_us,
    int qnx_channel_id,
    bool stress_test,
    bool json_output)
{
    int wait_status = 0;
    const uint32_t state = atomic_load_explicit(
        &watchdog->workers[worker->id - 1U].state, memory_order_acquire);
    if (state == BASTION_WORKER_MISSED) {
        if (bastion_fault_terminate_process(
                worker->pid, TERMINATION_GRACE_MS, &wait_status) != BASTION_OK) {
            return -1;
        }
    } else {
        const bastion_result_t reap_result =
            bastion_fault_reap_process(worker->pid, &wait_status);
        if (reap_result == BASTION_ERR_EMPTY) {
            return 0;
        }
        if (reap_result != BASTION_OK) {
            return -1;
        }
        bastion_fault_request_safe_state(watchdog);
        uint64_t event_time = 0;
        if (bastion_clock_now_ns(&event_time) != BASTION_OK) {
            return -1;
        }
        const bastion_telemetry_event_t event = {
            .timestamp_ns = event_time,
            .heartbeat_age_us = 0,
            .jitter_us = 0,
            .worker_id = worker->id,
            .event_type = BASTION_EVENT_WORKER_FAULT
        };
        (void)bastion_telemetry_publish(telemetry, &event);
        atomic_store_explicit(
            &watchdog->workers[worker->id - 1U].state,
            BASTION_WORKER_FAULTED, memory_order_release);
    }
    worker->active = false;
    worker->pid = (pid_t)-1;

    if (worker->restart_count >= MAX_RESTARTS) {
        if (!json_output) {
            (void)fprintf(stderr,
                          "worker %" PRIu32
                          " exceeded bounded restart budget; fail-safe latched\n",
                          worker->id);
        }
        return 1;
    }

    ++worker->restart_count;
    const char *restart_mode =
        stress_test ? "healthy" : worker->initial_mode;
    const pid_t new_pid = spawn_worker(
        worker_path, telemetry->name, worker->id,
        restart_mode, interval_us, qnx_channel_id);
    if (new_pid <= 0) {
        return -1;
    }
    worker->pid = new_pid;
    worker->active = true;
    bastion_watchdog_record_restart(
        watchdog, telemetry, worker->id, new_pid, worker->restart_count);
    if (deadline_us == 0) {
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    bool stress_test = false;
    bool json_output = false;
    bool workers_were_specified = false;
    uint64_t workers_value = 1;
    uint64_t deadline_us = DEFAULT_DEADLINE_US;
    uint64_t duration_seconds = 0;
    const char *worker_mode = "healthy";

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--stress-test") == 0) {
            stress_test = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            json_output = true;
        } else if (strcmp(argv[i], "--workers") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &workers_value) == -1 ||
                workers_value == 0 || workers_value > BASTION_MAX_WORKERS) {
                print_usage(argv[0]);
                return EXIT_FAILURE;
            }

            workers_were_specified = true;
        } else if (strcmp(argv[i], "--deadline-us") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &deadline_us) == -1 ||
                deadline_us < 4U ||
                deadline_us > UINT64_MAX / UINT64_C(1000)) {
                print_usage(argv[0]);
                return EXIT_FAILURE;
            }
        } else if (strcmp(argv[i], "--worker-mode") == 0 && i + 1 < argc) {
            worker_mode = argv[++i];
            if (parse_mode(worker_mode) == -1) {
                print_usage(argv[0]);
                return EXIT_FAILURE;
            }
        } else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &duration_seconds) == -1 ||
                duration_seconds == 0 || duration_seconds > 86400U) {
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
    if (stress_test && !workers_were_specified) {
        workers_value = 4;
    }

    if (install_lifecycle_handlers() == -1) {
        (void)fprintf(stderr, "signal handler setup failed: %s\n",
                      strerror(errno));
        return EXIT_FAILURE;
    }

    bastion_watchdog_t watchdog;
    if (bastion_watchdog_init(&watchdog) != BASTION_OK) {
        (void)fprintf(stderr, "watchdog initialization failed\n");
        return EXIT_FAILURE;
    }

    char shm_name[BASTION_SHM_NAME_LENGTH];
    uint64_t startup_ns = 0;
    if (bastion_clock_now_ns(&startup_ns) != BASTION_OK) {
        (void)fprintf(stderr, "monotonic clock initialization failed\n");
        return EXIT_FAILURE;
    }
    const int shm_name_length = snprintf(
        shm_name, sizeof(shm_name), "/bastion_rt_%ld_%llu",
        (long)getpid(), (unsigned long long)startup_ns);
    if (shm_name_length < 0 ||
        (size_t)shm_name_length >= sizeof(shm_name)) {
        (void)fprintf(stderr, "shared-memory name construction failed\n");
        return EXIT_FAILURE;
    }

    bastion_telemetry_t telemetry;
    if (bastion_telemetry_create(&telemetry, shm_name) != BASTION_OK) {
        (void)fprintf(stderr, "telemetry creation failed: %s\n",
                      strerror(errno));
        return EXIT_FAILURE;
    }

    bastion_native_runtime_t native_runtime = {
        .channel_id = -1,
        .connection_id = -1,
        .timer_id = (timer_t)0,
        .initialized = false
    };
#if defined(__QNXNTO__)
    bastion_resource_manager_t resource_manager = {0};
    if (bastion_native_runtime_start(
            &native_runtime, MONITOR_INTERVAL_NS) != BASTION_OK) {
        (void)fprintf(stderr, "QNX pulse/timer initialization failed: %s\n",
                      strerror(errno));
        bastion_telemetry_close(&telemetry);
        return EXIT_FAILURE;
    }
    if (bastion_resource_manager_start(
            &resource_manager, &telemetry, &watchdog) != BASTION_OK) {
        (void)fprintf(stderr, "QNX resource manager initialization failed: %s\n",
                      strerror(errno));
        bastion_native_runtime_stop(&native_runtime);
        bastion_telemetry_close(&telemetry);
        return EXIT_FAILURE;
    }
#endif

    char worker_path[1024];
    if (build_worker_path(argv[0], worker_path, sizeof(worker_path)) == -1) {
        (void)fprintf(stderr, "worker executable path is too long\n");
#if defined(__QNXNTO__)
        bastion_resource_manager_stop(&resource_manager);
        bastion_native_runtime_stop(&native_runtime);
#endif
        bastion_telemetry_close(&telemetry);
        return EXIT_FAILURE;
    }

    supervised_worker_t workers[BASTION_MAX_WORKERS];
    memset(workers, 0, sizeof(workers));
    const uint32_t worker_count = (uint32_t)workers_value;
    const uint64_t interval_us = deadline_us / 4U;
    uint32_t started = 0;
    bool startup_failed = false;
    for (uint32_t i = 0; i < worker_count; ++i) {
        supervised_worker_t *worker = &workers[i];
        worker->id = i + 1U;
        worker->pid = (pid_t)-1;
        worker->active = false;
        const char *mode = worker_mode;
        if (stress_test) {
            if (i == 1U) {
                mode = worker_count >= 4U ? "healthy" : "hang";
            } else if (i == 2U) {
                mode = worker_count >= 4U ? "jitter" : "fault";
            } else if (i == 3U) {
                mode = "fault";
            } else {
                mode = "healthy";
            }
        }
        (void)snprintf(
            worker->initial_mode, sizeof(worker->initial_mode), "%s", mode);
        const pid_t pid = spawn_worker(
            worker_path, telemetry.name, worker->id, mode, interval_us,
            native_runtime.channel_id);
        if (pid <= 0 ||
            bastion_watchdog_register_process(
                &watchdog, &telemetry, worker->id, pid, deadline_us, 0) !=
                BASTION_OK) {
            if (pid > 0) {
                int status = 0;
                (void)bastion_fault_terminate_process(
                    pid, TERMINATION_GRACE_MS, &status);
            }
            startup_failed = true;
            break;
        }
        worker->pid = pid;
        worker->active = true;
        ++started;
    }
    if (startup_failed) {
        (void)fprintf(stderr, "worker process startup failed: %s\n",
                      strerror(errno));
        for (uint32_t i = 0; i < started; ++i) {
            int status = 0;
            (void)bastion_fault_terminate_process(
                workers[i].pid, TERMINATION_GRACE_MS, &status);
        }
#if defined(__QNXNTO__)
        bastion_resource_manager_stop(&resource_manager);
        bastion_native_runtime_stop(&native_runtime);
#endif
        bastion_telemetry_close(&telemetry);
        return EXIT_FAILURE;
    }

    (void)setvbuf(stdout, NULL, _IOLBF, 0);
    if (json_output) {
        (void)printf("{\"event\":\"started\",\"workers\":%u,"
                     "\"deadline_us\":%llu}\n",
                     worker_count, (unsigned long long)deadline_us);
    } else {
        (void)printf("Bastion-RT online: workers=%u deadline=%llu us shm=%s\n",
                     worker_count, (unsigned long long)deadline_us, shm_name);
    }

    uint64_t run_started_ns = 0;
    if (bastion_clock_now_ns(&run_started_ns) != BASTION_OK) {
        (void)fprintf(stderr, "monotonic clock read failed\n");
        startup_failed = true;
    }
    int exit_status = EXIT_SUCCESS;
    bool exhausted_restart_budget = false;
    poll_latency_stats_t poll_latency = {0};
    while (!startup_failed && !shutdown_requested) {
        uint64_t poll_started_ns = 0;
        if (bastion_clock_now_ns(&poll_started_ns) != BASTION_OK) {
            (void)fprintf(stderr, "monotonic clock read failed\n");
            exit_status = EXIT_FAILURE;
            break;
        }
        if (bastion_watchdog_tick(&watchdog, &telemetry) != BASTION_OK) {
            (void)fprintf(stderr, "watchdog tick failed\n");
            exit_status = EXIT_FAILURE;
            break;
        }
        uint64_t poll_finished_ns = 0;
        if (bastion_clock_now_ns(&poll_finished_ns) != BASTION_OK ||
            poll_finished_ns < poll_started_ns) {
            (void)fprintf(stderr, "monotonic clock read failed\n");
            exit_status = EXIT_FAILURE;
            break;
        }
        record_poll_latency(&poll_latency, poll_finished_ns - poll_started_ns);
        drain_telemetry(&telemetry, json_output);

        for (uint32_t i = 0; i < worker_count; ++i) {
            if (!workers[i].active) {
                continue;
            }
            const int failure_result = handle_worker_failure(
                &workers[i], &watchdog, &telemetry, worker_path, deadline_us,
                interval_us, native_runtime.channel_id, stress_test,
                json_output);
            if (failure_result < 0) {
                (void)fprintf(stderr,
                              "worker %" PRIu32
                              " containment/restart failed: %s\n",
                              workers[i].id, strerror(errno));
                exit_status = EXIT_FAILURE;
                exhausted_restart_budget = true;
                break;
            }
            if (failure_result > 0) {
                exhausted_restart_budget = true;
                if (!stress_test) {
                    exit_status = EXIT_FAILURE;
                }
                break;
            }
        }
        if (exhausted_restart_budget) {
            break;
        }

        uint64_t now_ns = 0;
        if (bastion_clock_now_ns(&now_ns) != BASTION_OK) {
            (void)fprintf(stderr, "monotonic clock read failed\n");
            exit_status = EXIT_FAILURE;
            break;
        }
        const uint64_t effective_duration_ns =
            stress_test ? STRESS_DURATION_NS : duration_seconds *
                                                 UINT64_C(1000000000);
        if ((stress_test || duration_seconds > 0) &&
            now_ns - run_started_ns >= effective_duration_ns) {
            break;
        }
#if defined(__QNXNTO__)
        if (bastion_native_runtime_wait(&native_runtime) != BASTION_OK) {
            (void)fprintf(stderr, "QNX pulse receive failed: %s\n",
                          strerror(errno));
            exit_status = EXIT_FAILURE;
            break;
        }
#else
        if (sleep_ns(MONITOR_INTERVAL_NS) == -1) {
            (void)fprintf(stderr, "monitor sleep failed: %s\n",
                          strerror(errno));
            exit_status = EXIT_FAILURE;
            break;
        }
#endif
    }

    for (uint32_t i = 0; i < worker_count; ++i) {
        if (workers[i].active) {
            int status = 0;
            if (bastion_fault_terminate_process(
                    workers[i].pid, TERMINATION_GRACE_MS, &status) !=
                BASTION_OK) {
                (void)fprintf(stderr, "failed to stop worker %" PRIu32 "\n",
                              workers[i].id);
                exit_status = EXIT_FAILURE;
            }
            workers[i].active = false;
        }
    }

#if defined(__QNXNTO__)
    bastion_resource_manager_stop(&resource_manager);
    bastion_native_runtime_stop(&native_runtime);
#endif
    drain_telemetry(&telemetry, json_output);
    bastion_jitter_stats_t jitter_stats = {0};
    if (bastion_watchdog_get_jitter_stats(&watchdog, &jitter_stats) !=
        BASTION_OK) {
        (void)fprintf(stderr, "jitter statistics read failed\n");
        exit_status = EXIT_FAILURE;
    }
    const uint64_t average_jitter_us = jitter_stats.samples == 0
        ? 0
        : jitter_stats.total_us / jitter_stats.samples;
    const uint64_t faults =
        atomic_load_explicit(&watchdog.fault_count, memory_order_relaxed);
    const uint64_t dropped = atomic_load_explicit(
        &telemetry.shared->dropped_events, memory_order_relaxed);
    uint64_t recovery_count = 0;
    for (uint32_t i = 0; i < worker_count; ++i) {
        recovery_count += workers[i].restart_count;
    }
    const uint64_t average_poll_us = poll_latency.count == 0
        ? 0
        : poll_latency.total_us / poll_latency.count;
    const uint64_t p99_poll_us = poll_latency_p99_us(&poll_latency);
    if (json_output) {
        (void)printf("{\"event\":\"summary\",\"faults\":%llu,"
                     "\"jitter_samples\":%llu,\"jitter_min_us\":%llu,"
                     "\"jitter_max_us\":%llu,\"jitter_avg_us\":%llu,"
                     "\"poll_samples\":%llu,\"poll_min_us\":%llu,"
                     "\"poll_avg_us\":%llu,\"poll_p99_us\":%llu,"
                     "\"poll_max_us\":%llu,\"recovery_count\":%llu,"
                     "\"telemetry_dropped\":%llu,\"safe_state\":%s}\n",
                     (unsigned long long)faults,
                     (unsigned long long)jitter_stats.samples,
                     (unsigned long long)jitter_stats.minimum_us,
                     (unsigned long long)jitter_stats.maximum_us,
                     (unsigned long long)average_jitter_us,
                     (unsigned long long)poll_latency.count,
                     (unsigned long long)poll_latency.minimum_us,
                     (unsigned long long)average_poll_us,
                     (unsigned long long)p99_poll_us,
                     (unsigned long long)poll_latency.maximum_us,
                     (unsigned long long)recovery_count,
                     (unsigned long long)dropped,
                     bastion_watchdog_safe_state_requested(&watchdog)
                         ? "true"
                         : "false");
    } else {
        (void)printf(
            "Stopped: faults=%llu jitter_samples=%llu jitter_min=%lluus "
            "jitter_max=%lluus jitter_avg=%lluus "
            "poll_min=%lluus poll_avg=%lluus poll_p99=%lluus "
            "poll_max=%lluus recovery_count=%llu telemetry_dropped=%llu "
            "safe_state=%s\n",
            (unsigned long long)faults,
            (unsigned long long)jitter_stats.samples,
            (unsigned long long)jitter_stats.minimum_us,
            (unsigned long long)jitter_stats.maximum_us,
            (unsigned long long)average_jitter_us,
            (unsigned long long)poll_latency.minimum_us,
            (unsigned long long)average_poll_us,
            (unsigned long long)p99_poll_us,
            (unsigned long long)poll_latency.maximum_us,
            (unsigned long long)recovery_count,
            (unsigned long long)dropped,
            bastion_watchdog_safe_state_requested(&watchdog) ? "yes" : "no");
    }
    bastion_telemetry_close(&telemetry);
    return exit_status;
}
