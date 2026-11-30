# mperf

mperf - A `perf stat`-like tool for macOS (Apple Silicon and Intel).

## Overview

This tool provides access to hardware performance counters (PMCs) on macOS via a simple CLI interface, similar to Linux's `perf stat`. It works on both Apple Silicon (M1/M2/M3/M4) and Intel Macs.

Linux `perf stat` uses exact hardware counting when the number of requested events fits within the CPU's physical PMU counters (typically 4-8 on x86_64, ~7 on ARM64). Beyond that limit, the kernel enables time-division multiplexing and scales the counts — producing estimates, not exact values. mperf's PET approach is fundamentally sampling-based: all requested counters (up to 10) are always physically active, but values are captured via periodic kernel snapshots rather than continuous counting.

## Permissions & Security

### Why Root is Required

The kpc (kernel performance counters) APIs used by this tool require root privileges. This is enforced by XNU (the macOS kernel) via the `kpc_force_all_ctrs_set` sysctl.

```
$ ./mperf -e cycles -- echo hello
Error: Root privileges required (run with sudo)

$ sudo ./mperf -e cycles -- echo hello
hello

 Performance counter stats for 'echo hello':

             1,234,567  cycles
```

Note that only the PMU needs root: the measured command, and files opened for `-o` and `--control`, belong to the invoking user (`SUDO_UID` under sudo).

### Running without sudo

```bash
dune build
sudo install -d /usr/local/bin
sudo install -o root -g wheel -m 4755 _build/default/bin/mperf /usr/local/bin/
```

Redo the install after each rebuild. A setuid install only lets `-p` attach to your own processes.

Every run resets system-wide kdebug/kperf state, ending any other tracing session (`fs_usage`, Instruments). To restrict a setuid install to admins, use `-g admin -m 4750` instead.

### What's NOT Required

| Requirement          | Needed? |
|----------------------|---------|
| Root/sudo            | ✅ Yes (or setuid) |
| Disable SIP          | ❌ No   |
| Code signing         | ❌ No   |
| Notarization         | ❌ No   |
| Kernel extension     | ❌ No   |
| Special entitlements | ❌ No   |

### Security Notes

- The tool uses Apple's private `kperf.framework` and `kperfdata.framework`
- These are undocumented APIs that could change with macOS updates
- It configures kernel tracing and the counters while running, and resets them on exit, Ctrl+C or SIGTERM (not SIGKILL).

## Building

```bash
# Build mperf and the OCaml library, and run the tests.
# This also leaves a copy at ./mperf, used in the examples below.
dune build
dune test

# Or install mperf into your opam switch. --working-dir builds
# uncommitted changes too; without it opam builds the last commit.
opam install . --with-test --working-dir
```

## Usage

### CLI Tool

```bash
# Basic usage (defaults to cycles + instructions)
sudo ./mperf -- ./my_benchmark

# Specify events (repeated -e, or a comma-separated list, as perf stat allows)
sudo ./mperf -e cycles -e instructions -e l1d-load-misses -- ./benchmark
sudo ./mperf -e cycles,instructions,l1d-load-misses -- ./benchmark

# JSON output (for scripting/parsing)
sudo ./mperf -j -e cycles -e instructions -- ./benchmark

# List available events
./mperf -l

# Count a running process until it exits
sudo ./mperf -p 1234

# Armed attach for harnesses, as with perf stat: write "enable" to ctl,
# mperf answers "ack" on ack once counting
sudo ./mperf -p 1234 --delay -1 --control fifo:ctl,ack
```

As with `perf stat -p`, an attached run has no user/sys lines and exits 0. A launched command under `--delay -1` is held until counting starts.

Control commands are read and acknowledged as perf does, before and during counting. `disable` ends the counted window for good, since PET cannot be paused: a later `enable` is acknowledged but changes nothing. After `disable` the elapsed time covers the counted window, but user and sys time still cover the whole command.

If you installed with `opam install`, run `sudo "$(which mperf)"` in place of `sudo ./mperf`, because `sudo` doesn't search your opam switch's `bin` directory.

### Example Output

**Text format:**
```
 Performance counter stats for './my_benchmark':

           525.43 msec  task-clock
         1,234,567,890  cycles                    #    2.286 GHz
         2,345,678,901  instructions              #    1.90  insn per cycle
            12,345,678  l1d-load-misses

       0.543210000 seconds time elapsed

       0.520000000 seconds user
       0.020000000 seconds sys
```

Digit grouping follows the environment's locale, as it does in `perf stat`;
under `LC_ALL=C` the counters print unseparated.

**JSON format:**

`-j` emits newline-delimited JSON in the same shape as perf 7.0's
`perf stat --json -e`: one object per event, no enclosing array, and no
metrics or footer.

```json
{"counter-value" : "525.430000", "unit" : "msec", "event" : "task-clock", "event-runtime" : 525430000, "pcnt-running" : 100.00}
{"counter-value" : "1234567890.000000", "unit" : "", "event" : "cycles", "event-runtime" : 525430000, "pcnt-running" : 100.00}
{"counter-value" : "543210000.000000", "unit" : "", "event" : "duration_time", "event-runtime" : 1, "pcnt-running" : 100.00}
```

As in perf, `event-runtime` is the task-clock time in nanoseconds, and the
tool events `duration_time`, `user_time` and `system_time` give nanoseconds
with an `event-runtime` of 1. PET keeps every counter active for the whole
run, so `pcnt-running` is always `100.00`. To get elapsed, user and sys
times in JSON, name those tool events with `-e`.

### Derived metrics

In text output, mperf prints a counter's derived metric beside it, as
`perf stat` does:

| Counter        | Metric           | Computed as             |
|----------------|------------------|-------------------------|
| `cycles`       | `GHz`            | cycles / task-clock     |
| `instructions` | `insn per cycle` | instructions / cycles   |

`GHz` appears only when `task-clock` is in the event list. JSON carries no
metrics, matching perf 7.0 with `-e`.

### OCaml Library

An OCaml wrapper is provided for future integration with OCaml benchmarking tooling. The opam package and library are `macperf` (`(libraries macperf)` in dune), and the module is `Mperf`.

```ocaml
open Mperf

let () =
  (* Must run as root *)
  match run
    ~events:["cycles"; "instructions"; "l1d-load-misses"; "branch-misses"]
    ["./my_benchmark"; "--size"; "10000"]
  with
  | Ok result ->
    Printf.printf "IPC: %.2f\n" (get_ipc result);
    Printf.printf "Wall time: %.3f s\n" (wall_time_seconds result);

    (* Access specific counters *)
    (match get_counter "l1d-load-misses" result with
     | Some misses -> Printf.printf "L1D load misses: %Ld\n" misses
     | None -> ());

    (* Pretty print everything *)
    Format.printf "%a\n" pp_result result

  | Error e ->
    Printf.eprintf "Error: %s\n" (string_of_error e);
    exit 1
```

## Available Events

### Hardware Events

Each name counts the same thing wherever it is available. Where Apple Silicon and Intel count something differently, each gets its own name. `mperf -l` shows what each name counts and the PMU event it uses on your machine.

| Name               | Description                          | Availability  |
|--------------------|--------------------------------------|---------------|
| `cycles`           | Core clock cycles                    | Both          |
| `instructions`     | Retired instructions                 | Both          |
| `branches`         | Retired branches                     | Both          |
| `branch-misses`    | Mispredicted branches                | Both          |
| `l1d-load-misses`  | Loads that missed the L1 data cache  | Both          |
| `l1i-misses`       | L1 instruction cache misses          | Both          |
| `l1d-store-misses` | Stores that missed the L1 data cache | Apple Silicon |
| `l1d-tlb-misses`   | L1 data TLB misses                   | Apple Silicon |
| `l1i-tlb-misses`   | L1 instruction TLB misses            | Apple Silicon |
| `l2-dtlb-misses`   | L2 TLB misses for data               | Apple Silicon |
| `l2-itlb-misses`   | L2 TLB misses for instructions       | Apple Silicon |
| `map-stalls`       | Map unit stall cycles                | Apple Silicon |
| `dispatch-stalls`  | Dispatch stall cycles                | Apple Silicon |
| `dtlb-load-walks`  | Page walks for loads                 | Intel         |
| `dtlb-store-walks` | Page walks for stores                | Intel         |
| `itlb-walks`       | Page walks for instruction fetches   | Intel         |
| `llc-misses`       | Last-level cache misses              | Intel         |
| `ref-cycles`       | Reference cycles                     | Intel         |

### Software and Tool Events

| Event                   | Description                                  |
|-------------------------|----------------------------------------------|
| `task-clock`            | On-CPU time of the command's threads, in msec |
| `page-faults`, `faults` | Page faults taken by the command's threads   |
| `duration_time`         | Elapsed wall time, in ns                     |
| `user_time`             | User CPU time, in ns (0 when attached)       |
| `system_time`           | System CPU time, in ns (0 when attached)     |

These come from a kernel trace of context switches and page faults rather
than from the PMU, so they don't take up a hardware counter.

### Raw Events

Any event in your CPU's PMC database can be named directly, e.g. `-e L1D_CACHE_WRITEBACK`. `mperf -l` lists them and names the database in use (the files are in `/usr/share/kpep/`).

## How It Works: PET (Profile Every Thread)

Programs can have many pthreads. A naive approach of measuring just one thread would miss most of the work.

This tool uses Apple's **Profile Every Thread (PET)** mechanism:

1. **Timer-based sampling**: A kernel timer fires every N milliseconds (default: 1ms)
2. **Per-thread snapshots**: On each tick, the kernel samples PMC values for ALL threads matching our PID filter
3. **kdebug tracing**: Samples are written to a kernel trace buffer with thread IDs
4. **Aggregation**: We track first/last sample per thread, compute deltas, sum across all threads

```
Thread 1: [sample_0] -------- [sample_1] -------- [sample_N]
Thread 2:      [sample_0] -------- [sample_1] -------- [sample_N]
Thread 3:           [sample_0] -------- [sample_1] -------- [sample_N]
...

Result = Σ (thread_last - thread_first) for all threads
```

### Sampling Period Trade-offs

```bash
# Default: 1ms period - good balance
sudo ./mperf -e cycles -e instructions -- ./benchmark

# Faster sampling (0.5ms) - more accurate for short-lived threads
sudo ./mperf -P 0.5 -e cycles -e instructions -- ./short_benchmark

# Slower sampling (5ms) - less overhead for long-running programs
sudo ./mperf -P 5 -e cycles -e instructions -- ./long_benchmark
```

- **Faster sampling:** More accurate (catches short-lived threads) but higher overhead
- **Slower sampling:** Less overhead but may miss threads that live < sample_period

### What Gets Measured

| Entity          | Measured?  | Notes                         |
|-----------------|------------|-------------------------------|
| Main thread     | ✅ Yes     |                               |
| OCaml domains   | ✅ Yes     | All domain threads            |
| Systhreads      | ✅ Yes     | OCaml Thread module           |
| C pthreads      | ✅ Yes     | From FFI/bindings             |
| Child processes | ❌ No      | Only target PID               |
| Kernel time     | ⚠️ Partial | Counts if thread is scheduled |

## Limitations

### Counter Limits

The number of hardware counters varies by architecture:

| Architecture  | Fixed Counters | Configurable Counters | Max Events |
|---------------|----------------|-----------------------|------------|
| Apple Silicon | 2              | 8                     | 10         |
| Intel         | 3              | 4-8 (varies by model) | 7-11       |

Software and tool events don't count toward this, up to 16 events in all.

Run `./mperf -l` to see the counter counts for your CPU.

### Sampling Accuracy

PET is sampling-based, not exact counting:
- Very short-lived threads (< sampling period) may be missed entirely
- Counter values are aggregated from samples, not exact totals
- For very short benchmarks, it would be better to run multiple iterations

### Thread Limits

The tool tracks up to 256 unique threads. For programs with more threads, some data may be lost (with a warning).

### Known Issues

- **M4 MacBook Pro bug**: There was a kernel bug causing `kpc_set_config` to fail on some M4 MacBook Pro models. This appears to be fixed in macOS 15.4+.
- **Very short programs**: Programs completing in < 2× sample period may have no samples. Increase iterations or decrease sample period.

## Comparison with Linux perf stat

| Feature        | perf stat (Linux)                          | mperf (macOS)                        |
|----------------|--------------------------------------------|-------------------------------------------|
| Invocation     | `perf stat -e events -- cmd`               | `sudo mperf -e events -- cmd`, or without sudo once setuid |
| Counting       | Exact when within HW counter limit; scaled estimates when multiplexing | Sampling-based (PET), all counters always active |
| Root required  | Some events                                | All events                                |
| Output formats | Text, JSON, CSV                            | Text, JSON                                |
| JSON shape     | NDJSON, one object per counter, no footer  | Same                                      |
| Software and tool events | `task-clock`, `page-faults`, `duration_time`, `user_time`, `system_time`, and more | Those five |
| Report stream  | stderr; `-o`, `--append`, `--log-fd`       | Same                                      |
| Exit status    | Command's exit code, or 128 + signal       | Same                                      |
| Attach         | `-p PID`                                   | Same                                      |
| Child processes| Counted (`--inherit`, the default)         | Not counted; `--inherit` is accepted with a warning |
| Armed start    | `--delay -1 --control fifo:\|fd:`         | Same; one `enable`/`disable` window      |
| HW counters    | 4-8 GP + 3-4 fixed (varies by CPU)        | Varies: 2-3 fixed + 4-8 configurable      |
| Multiplexing   | Yes, with time-scaled estimates            | No (hard limit of 10 events)              |
| Process scope  | Direct measurement                         | PID-filtered kernel sampling              |
| Event naming   | Standardised                               | mperf names with one meaning each, or raw PMU names |
| API            | Public `perf_event_open` syscall           | Private frameworks (may change)           |

## Credits

Based on [ibireme's kpc_demo.c](https://gist.github.com/ibireme/173517c208c7dc333ba962c1f0d67d12) (public domain).

PMC event documentation from:
- [jiegec/apple-pmu](https://github.com/jiegec/apple-pmu)
- [Apple Silicon CPU Optimization Guide](https://developer.apple.com/documentation/apple-silicon/cpu-optimization-guide)

## License

MIT


TODO

 - [x] Port to x86_64 macOS versions, there should be similar PMC counters available.
