# Bastion-RT 🛡️

> **Deterministic, zero-allocation watchdog and process fault-containment
> prototype for QNX 8.0 POSIX systems and Linux development.**

[![QNX 8.0 target](https://img.shields.io/badge/target-QNX%208.0-blue?style=flat-square&logo=qnx)](https://www.qnx.com)
[![CI](https://github.com/brysyl/Baston-RT/actions/workflows/ci.yml/badge.svg)](https://github.com/brysyl/Baston-RT/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg?style=flat-square)](LICENSE)
[![C17](https://img.shields.io/badge/standard-C17-orange.svg?style=flat-square)](https://en.wikipedia.org/wiki/C17_(C_standard))

## Overview

Bastion-RT supervises isolated worker **processes** using shared-memory
heartbeats, monotonic deadlines, bounded termination, and a one-restart policy.
It is a development prototype, not a certified safety component. It does not
guarantee hard-real-time performance, recover arbitrary corrupted state, or
operate actuators. Integrators must connect the safe-state latch to an
independently verified system safety mechanism.

The watchdog tick, worker heartbeat update, telemetry ring push/pop, and fatal
signal handler paths do not call heap allocation functions. Memory is allocated
or mapped before worker monitoring starts. Linux results are functional
verification only; they are not QNX timing or certification evidence.

## Architecture

```mermaid
graph TD
    subgraph Supervisor["Bastion-RT supervisor"]
        W["watchdog.c<br/>ClockCycles / monotonic deadlines"]
        P["QNX Channel + Timer pulses"]
        F["fault_handler.c<br/>bounded process containment"]
        T["telemetry.c<br/>shared memory + SPSC ring + resmgr"]
        CLI["main.c<br/>CLI, worker lifecycle, dashboard"]
        CLI --> W
        P -->|timer pulse / heartbeat pulse| CLI
        W -->|missed deadline| F
        W --> T
        CLI --> T
    end
    subgraph Workers["Isolated worker processes"]
        A["bastion_worker: healthy / jitter"]
        B["bastion_worker: hang / fault"]
    end
    A -->|atomic heartbeat + QNX pulse| T
    B -->|atomic heartbeat + QNX pulse / fatal exit| T
    F -->|terminate and bounded respawn| B
    T -->|SPSC telemetry events| CLI
```

## Project layout

```text
.devcontainer/devcontainer.json
CMakeLists.txt
include/bastion.h
src/main.c
src/worker.c
src/watchdog.c
src/fault_handler.c
src/telemetry.c
```

## GitHub Codespaces (Linux)

The devcontainer installs C/C++ tools, CMake, and Ninja. From the repository
root, configure, build, and run:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/bastion_daemon --help
./build/bastion_daemon --stress-test
```

The four-worker stress run starts two healthy workers, a jitter-spike worker,
and a faulting worker. Faulted workers are isolated and get one bounded
replacement before the two-second demo ends.
To exercise two ordinary healthy workers for five seconds:

```sh
./build/bastion_daemon --workers 2 --deadline-us 100000 --duration 5
```

Machine-readable events and summary are available with `--json`:

```sh
./build/bastion_daemon --stress-test --json
```

For the complete benchmark and checklist presentation:

```sh
./scripts/demo_benchmark.sh
```

It performs a Release build, audits watchdog/telemetry object symbols for heap
allocator references, runs the four-worker demo, reports observed tick duration
min/average/p99/max and restart count, then prints a QNX 8.0 deployment
checklist. Fault-to-restart latency is computed from event timestamps; all
reported values are measurements from that particular Linux run, not guarantees.
The p99 tick figure is a power-of-two histogram upper-bound estimate.

Run the CI-equivalent local checks:

```sh
ctest --test-dir build --output-on-failure
./scripts/audit_hotpath.sh build
./scripts/verify_qnx_paths.sh
```

For focused worker behavior, `--worker-mode healthy|jitter|hang|fault` applies
the selected mode to each worker. `--workers` accepts 1–32;
`--deadline-us` must be at least 4. The default heartbeat interval is one
quarter of the selected deadline. `--duration` is optional for normal operation
and accepts 1–86400 seconds. The JSON summary includes min/max/average
deadline-overrun jitter. SIGINT/SIGTERM request shutdown.

If Ninja is unavailable outside the devcontainer, use CMake's default
generator:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## QNX SDP 8.0 and QEMU

Use the QNX SDP 8.0 environment shell and the compiler variant matching the
QEMU target. For an x86-64 QNX image, configure the environment and build with
`qcc`:

```sh
export QNX_HOST=/path/to/qnx800/host/linux/x86_64
export QNX_TARGET=/path/to/qnx800/target/qnx
export PATH="$QNX_HOST/usr/bin:$PATH"

cmake -S . -B build-qnx \
  -DCMAKE_TOOLCHAIN_FILE=cmake/qnx-sdp80.cmake \
  -DBASTION_QNX_ARCH=x86_64 \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build-qnx
```

For a QNX AArch64 target, use `-DBASTION_QNX_ARCH=aarch64`; the toolchain
selects the `gcc_ntoaarch64le` compiler variant. Both settings require
`QNX_HOST` and `QNX_TARGET` to be exported by the SDP shell.

Alternatively, compile directly from the SDP shell (the variant below is for
x86-64):

```sh
qcc -Vgcc_ntox86_64 -std=c17 -D_POSIX_C_SOURCE=200809L \
  -Wall -Wextra -Werror -O3 -pthread -Iinclude \
  src/main.c src/watchdog.c src/fault_handler.c src/telemetry.c \
  -o bastion_daemon
qcc -Vgcc_ntox86_64 -std=c17 -D_POSIX_C_SOURCE=200809L \
  -Wall -Wextra -Werror -O3 -pthread -Iinclude \
  src/worker.c src/watchdog.c src/fault_handler.c src/telemetry.c \
  -o bastion_worker
```

Copy both binaries to the QNX 8.0 x86-64 QEMU guest filesystem, boot the
QNX image using the launch command supplied by that image's BSP, then run in
the guest:

```sh
./bastion_daemon --help
./bastion_daemon --stress-test --workers 4 --json
```

On QNX, the monitor blocks on a private microkernel channel. `TimerCreate` with
`SIGEV_PULSE_INIT` supplies the periodic watchdog tick; each worker attaches to
that channel and sends heartbeat pulses with `MsgSendPulse` after updating its
shared-memory slot. The main loop receives pulses with `MsgReceivePulse` rather
than polling with `nanosleep`. The POSIX/Linux build retains its monotonic
sleep-driven monitor.

The QNX telemetry module attaches read-only diagnostic resources at
`/dev/bastion/status` and `/dev/bastion/telemetry`; inspect them from another
guest shell:

```sh
cat /dev/bastion/status
cat /dev/bastion/telemetry
```

QNX BSP images differ in boot firmware, disk layout, and QEMU device arguments;
there is no universal QEMU launch command or image filename. The QEMU guest
must provide POSIX shared memory and process APIs used by the program. Select
the `qcc -V` compiler variant to match the guest architecture; the example
above is not appropriate for other target architectures.

## QNX 8.0 integration evidence / mapping

The following are source-level integration points, not a claim that this
Codespaces Linux host has run the QNX compiler or QEMU guest:

| File | QNX-specific implementation |
|---|---|
| [src/watchdog.c](src/watchdog.c) | Under `__QNXNTO__`, uses `<sys/neutrino.h>`/`<sys/syspage.h>`, `ClockCycles()`, `ChannelCreate`, `ConnectAttach`, `MsgReceivePulse`, `TimerCreate`, `SIGEV_PULSE_INIT`, `timer_settime`, and worker `MsgSendPulse`; non-QNX timing uses `clock_gettime(CLOCK_MONOTONIC)`. |
| [CMakeLists.txt](CMakeLists.txt) | Recognizes QNX system builds and the `QNX_TARGET` environment, selects `qcc` when needed, and configures both executables. |
| [cmake/qnx-sdp80.cmake](cmake/qnx-sdp80.cmake) | Selects QNX SDP `qcc` x86-64 or AArch64 variants and roots target headers/libraries in `QNX_TARGET`. |
| [src/worker.c](src/worker.c) | Attaches its process to the supervisor channel and signals heartbeat pulses on QNX after its atomic shared-memory update. |
| [src/telemetry.c](src/telemetry.c) | Uses POSIX `shm_open`, `mmap`, and C17 lock-free atomics; under QNX, attaches `/dev/bastion/status` and `/dev/bastion/telemetry` through `resmgr_attach`/`iofunc_func_init`. |
| [src/fault_handler.c](src/fault_handler.c) | Worker fatal handlers only perform a lock-free atomic state latch, async-signal-safe `write`, and `_Exit`; the parent uses `kill`/`waitpid` with bounded polling for isolation. |
| [src/main.c](src/main.c) | Uses POSIX `fork`/`exec`, supervision, CLI parsing, and bounded respawn policy. |
| [scripts/verify_qnx_paths.sh](scripts/verify_qnx_paths.sh) | Compiles every translation unit with `__QNXNTO__` set against local API stubs and `-Werror`; this is source syntax/interface validation only. |

The GitHub Actions workflow runs the Linux build/tests, allocator symbol audit,
and QNX-guarded stub syntax check on pushes and pull requests. The stub check is
not a substitute for compiling with QNX SDP 8.0 or running a QNX QEMU image.
Verify that the target ABI supports process-shared lock-free atomics; startup
checks the relevant atomic objects and rejects unsupported configurations.

## Timing and benchmark methodology

No latency or jitter benchmark numbers are claimed. To characterize a target,
build with the target-specific optimized compiler, pin/configure worker and
supervisor priorities using the system deployment policy, and collect repeated
`--json` runs under both idle and representative CPU/I/O load. Compare
heartbeat age, deadline-overrun `jitter_us`, fault response and telemetry
drop-count distributions. Repeat on the actual QNX QEMU guest and production
hardware; QEMU timing is not a substitute for target measurements.

The stress deadline and worker interval are configurable. Linux scheduler
latency and QEMU virtualization can produce missed deadlines even when the
worker code is healthy, especially with very small deadlines.

## Safety and concurrency boundaries

- Worker records and telemetry events are fixed-size. The worker heartbeat
  store and supervisor tick do not allocate heap memory.
- The telemetry event queue is lock-free **SPSC**: one supervisor producer and
  one exporter consumer. It is not an MPMC queue. Worker processes write only
  their own atomic heartbeat slots.
- A `SIGSEGV` or `SIGABRT` handler cannot safely resume a faulting process.
  The worker latches its shared fault state and exits; the supervisor observes
  process termination and applies a bounded restart budget.
- Deadline misses trigger process termination, one restart attempt, and a
  latched safe-state indication. A repeated failure exhausts the restart
  budget and stops supervision. Application-specific actuator safeing remains
  outside this prototype.
- Shared-memory atomics must be lock-free and ABI-compatible across processes.
  The program checks lock freedom, but platform/toolchain documentation and
  target validation are still required.

## License

MIT; see [LICENSE](LICENSE).
