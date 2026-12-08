#include "bastion.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef enum {
    WORKER_MODE_HEALTHY,
    WORKER_MODE_HANG,
    WORKER_MODE_JITTER,
    WORKER_MODE_FAULT
} worker_mode_t;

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

static int sleep_microseconds(uint64_t duration_us)
{
    const uint64_t nanoseconds = duration_us * UINT64_C(1000);
    struct timespec remaining = {
        .tv_sec = (time_t)(nanoseconds / UINT64_C(1000000000)),
        .tv_nsec = (long)(nanoseconds % UINT64_C(1000000000))
    };
    while (nanosleep(&remaining, &remaining) == -1) {
        if (errno != EINTR) {
            return -1;
        }
    }
    return 0;
}

static int parse_mode(const char *text, worker_mode_t *mode)
{
    if (strcmp(text, "healthy") == 0) {
        *mode = WORKER_MODE_HEALTHY;
    } else if (strcmp(text, "hang") == 0) {
        *mode = WORKER_MODE_HANG;
    } else if (strcmp(text, "jitter") == 0) {
        *mode = WORKER_MODE_JITTER;
    } else if (strcmp(text, "fault") == 0) {
        *mode = WORKER_MODE_FAULT;
    } else {
        return -1;
    }
    return 0;
}

static void print_usage(const char *program)
{
    (void)fprintf(stderr,
                  "Usage: %s --shm NAME --id ID --mode "
                  "healthy|hang|jitter|fault --interval-us US\n",
                  program);
}

int main(int argc, char **argv)
{
    const char *shm_name = NULL;
    const char *mode_text = NULL;
    uint64_t worker_id_value = 0;
    uint64_t interval_us = 0;
    uint64_t qnx_channel_value = 0;
    bool have_id = false;
    bool have_interval = false;
    bool have_qnx_channel = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--shm") == 0 && i + 1 < argc) {
            shm_name = argv[++i];
        } else if (strcmp(argv[i], "--id") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &worker_id_value) == -1) {
                print_usage(argv[0]);
                return EXIT_FAILURE;
            }
            have_id = true;
        } else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            mode_text = argv[++i];
        } else if (strcmp(argv[i], "--interval-us") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &interval_us) == -1) {
                print_usage(argv[0]);
                return EXIT_FAILURE;
            }
            have_interval = true;
        } else if (strcmp(argv[i], "--qnx-chid") == 0 && i + 1 < argc) {
            if (parse_u64(argv[++i], &qnx_channel_value) == -1 ||
                qnx_channel_value > INT32_MAX) {
                print_usage(argv[0]);
                return EXIT_FAILURE;
            }
            have_qnx_channel = true;
        } else {
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    worker_mode_t mode;
    if (shm_name == NULL || mode_text == NULL ||
        parse_mode(mode_text, &mode) == -1 || !have_id ||
        worker_id_value == 0 || worker_id_value > BASTION_MAX_WORKERS ||
        !have_interval || interval_us == 0 ||
        interval_us > UINT64_MAX / UINT64_C(4000)
#if defined(__QNXNTO__)
        || !have_qnx_channel
#else
        || have_qnx_channel
#endif
    ) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    const uint32_t worker_id = (uint32_t)worker_id_value;
    bastion_telemetry_t telemetry;
    if (bastion_telemetry_attach(&telemetry, shm_name) != BASTION_OK) {
        (void)fprintf(stderr, "worker %" PRIu32 ": telemetry attach failed: %s\n",
                      worker_id, strerror(errno));
        return EXIT_FAILURE;
    }
    if (bastion_fault_install_worker_handlers(&telemetry, worker_id) !=
        BASTION_OK) {
        (void)fprintf(stderr, "worker %" PRIu32 ": fault handler setup failed\n",
                      worker_id);
        bastion_telemetry_close(&telemetry);
        return EXIT_FAILURE;
    }

#if defined(__QNXNTO__)
    int qnx_connection_id = -1;
    if (bastion_native_worker_connect(
            getppid(), (int)qnx_channel_value, &qnx_connection_id) !=
        BASTION_OK) {
        (void)fprintf(stderr, "worker %" PRIu32
                      ": QNX pulse connection failed: %s\n",
                      worker_id, strerror(errno));
        bastion_telemetry_close(&telemetry);
        return EXIT_FAILURE;
    }
#endif

    uint32_t heartbeat_count = 0;
    for (;;) {
        bastion_result_t heartbeat_result =
            bastion_worker_heartbeat(&telemetry, worker_id);
        if (heartbeat_result == BASTION_ERR_INVALID) {
            if (sleep_microseconds(1000) == -1) {
                (void)fprintf(stderr, "worker startup wait failed: %s\n",
                              strerror(errno));
                bastion_telemetry_close(&telemetry);
                return EXIT_FAILURE;
            }
            continue;
        }
        if (heartbeat_result != BASTION_OK) {
            (void)fprintf(stderr, "worker heartbeat failed\n");
            bastion_telemetry_close(&telemetry);
            return EXIT_FAILURE;
        }
#if defined(__QNXNTO__)
        if (bastion_native_worker_pulse(qnx_connection_id, worker_id) !=
            BASTION_OK) {
            (void)fprintf(stderr, "worker %" PRIu32
                          ": QNX heartbeat pulse failed: %s\n",
                          worker_id, strerror(errno));
            bastion_native_worker_disconnect(qnx_connection_id);
            bastion_telemetry_close(&telemetry);
            return EXIT_FAILURE;
        }
#endif
        ++heartbeat_count;

        if (mode == WORKER_MODE_FAULT && heartbeat_count >= 10U) {
            (void)raise(SIGSEGV);
            return EXIT_FAILURE;
        }
        if (mode == WORKER_MODE_HANG && heartbeat_count >= 15U) {
            for (;;) {
                if (sleep_microseconds(interval_us) == -1) {
                    return EXIT_FAILURE;
                }
            }
        }

        uint64_t sleep_us = interval_us;
        if (mode == WORKER_MODE_JITTER && heartbeat_count % 5U == 0U) {
            sleep_us *= 4U;
        }
        if (sleep_microseconds(sleep_us) == -1) {
            (void)fprintf(stderr, "worker sleep failed: %s\n", strerror(errno));
            bastion_telemetry_close(&telemetry);
            return EXIT_FAILURE;
        }
    }
}
