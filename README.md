# Bastion-RT

Bastion-RT is a small C17/POSIX watchdog prototype for experimenting with
thread heartbeats, deadline detection, and shared-memory telemetry on Linux and
QNX-compatible environments. It is not a certified safety component and does
not itself guarantee hard-real-time deadlines, worker restart, or actuator
safeing. A real deployment must connect the latched safe-state request to a
system-specific, independently validated safety path.

## Project layout

```text
.devcontainer/devcontainer.json
CMakeLists.txt
include/bastion.h
src/watchdog.c
src/fault_handler.c
src/telemetry.c
src/main.c
```

## Build and run

Requires CMake 3.16+, a C17 compiler, pthreads, and POSIX shared-memory
interfaces. From the repository root:

```sh
cmake -B build && cmake --build build
./build/bastion_daemon --stress-test
```

The stress test starts one worker that continues heartbeating and another that
stops after 20 heartbeats. The watchdog detects the missed 100 ms deadline,
latches its safe-state request, displays telemetry, joins the workers, and
exits. To run a healthy worker for a bounded period:

```sh
./build/bastion_daemon --duration 10
```

`--help` lists the command-line options. The daemon creates a process-specific
POSIX shared-memory object and prints its name. The telemetry ring is single
producer/single consumer: the included terminal dashboard is its consumer. An
external exporter can attach using `bastion_telemetry_attach()` instead, but
must be the only consumer while doing so. The owner unlinks the object on
shutdown.

## Design and operational limits

- Worker records, histograms, and the 256-event telemetry ring are statically
  sized. The watchdog tick and heartbeat paths do not allocate heap memory.
- The watchdog uses `CLOCK_MONOTONIC`, atomic heartbeat timestamps, and
  `pthread_kill(thread, 0)` to check whether a registered thread still exists.
  POSIX does not provide a portable API to poll arbitrary thread execution
  state through `pthread_attr_t`; attributes configure worker creation here.
- Telemetry uses an SPSC ring in a `shm_open()`/`mmap()` region. Startup rejects
  platforms where its index atomics are not lock-free. Shared-memory atomic
  interoperability still depends on the target ABI and toolchain.
- `SIGINT` and `SIGTERM` request orderly shutdown. `SIGSEGV` and `SIGABRT` use
  only an async-signal-safe diagnostic write followed by `_Exit()`. A signal
  handler cannot safely resume a faulting thread or isolate/restart it.
  Recoverable fault isolation requires a separate worker process or
  platform-specific supervision.
- The configured 100 ms worker heartbeat deadline is a demonstration value,
  not a 50 microsecond jitter guarantee. Linux scheduling, timer resolution,
  compiler behavior, and hardware all affect observed latency. QNX compilation
  and timing characteristics must be validated with the actual QNX SDP,
  toolchain, scheduler configuration, and target hardware.

## API sketch

`include/bastion.h` exposes initialization, worker registration/heartbeat,
watchdog ticking, fault-state, and telemetry attach/publish/consume operations.
The application owns the decision and implementation for what a safe-state
request means; the watchdog does not restart threads or manipulate hardware.

## License

MIT; see [LICENSE](LICENSE).
