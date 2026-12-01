# mperf

mperf is a `perf stat`-like tool for macOS, supporting Apple Silicon and Intel CPUs, using the same macOS APIs as Instruments. It runs a command, or attaches to a running process, and reports hardware performance counters (PMCs) such as cycles, instructions and cache misses, summed over every thread of the process.

The project was created with the following goals:

1. Mirror the familiar Linux `perf stat` functionality
2. Support Apple Silicon and Intel Macs
3. Re-use Apple's own APIs, the kperf and kpc frameworks behind Instruments

The blog post [Quick Hardware Performance Counters on macOS ARM64](https://lambdafoo.com/posts/2026-03-25-mperf-hardware-counters-macos.html) explains why mperf exists and how it works.

## Building and Installing

```bash
# Build mperf and the OCaml library, and run the tests.
# This also leaves a copy at ./mperf, used in the examples below.
dune build
dune test

# Or install mperf into your opam switch.
opam install . --with-test --working-dir
```

mperf needs root to access the APIs it uses (see [Permissions and Security](#permissions-and-security)): run it under `sudo`, or install it setuid root.

To run an opam-installed mperf under `sudo`, use `sudo "$(which mperf)"`. To run it without `sudo`, install it setuid root, and redo this after each rebuild:

```bash
dune build
sudo install -d /usr/local/bin
sudo install -o root -g wheel -m 4755 _build/default/bin/mperf /usr/local/bin/
```

To restrict a setuid install to admins, use `-g admin -m 4750` instead.

## Usage

```bash
# Basic usage (defaults to cycles + instructions)
sudo ./mperf -- ./my_benchmark

# Specify events (repeated -e, or a comma-separated list)
sudo ./mperf -e cycles -e instructions -e l1d-load-misses -- ./benchmark
sudo ./mperf -e cycles,instructions,l1d-load-misses -- ./benchmark

# JSON output (for scripting/parsing)
sudo ./mperf -j -e cycles -e instructions -- ./benchmark

# List available events
./mperf -l

# Count a running process until it exits (the report has no
# user/sys lines, and mperf exits 0)
sudo ./mperf -p 1234

# Count only once a harness says so: mperf waits for "enable" on the
# FIFO ctl, starts counting, then writes "ack" to the FIFO ack
mkfifo ctl ack
sudo ./mperf -p 1234 --delay -1 --control fifo:ctl,ack
```

A launched command under `--delay -1` is held until counting starts. Control commands are read and acknowledged before and during counting. `disable` ends the counted window for good, since PET cannot be paused: a later `enable` is acknowledged but changes nothing. After `disable` the elapsed time covers the counted window, but user and sys time still cover the whole command.

### Output

mperf's report looks like this:

```
$ sudo ./mperf -e task-clock,cycles,instructions,l1d-load-misses -- ./my_benchmark
...
 Performance counter stats for './my_benchmark':

           525.43 msec  task-clock
         1,234,567,890  cycles                    #    2.286 GHz
         2,345,678,901  instructions              #    1.90  insn per cycle
            12,345,678  l1d-load-misses

       0.543210000 seconds time elapsed

       0.520000000 seconds user
       0.020000000 seconds sys
```

Beside `cycles` mperf prints the clock rate in GHz (cycles / task-clock), but only when `task-clock` is among the events. Beside `instructions` it prints instructions per cycle.

`-j` emits newline-delimited JSON in the same shape as perf 7.0's `perf stat --json -e`: one object per event, with no enclosing array, metrics or footer. Numbers never have thousands separators, whatever the locale.

```json
{"counter-value" : "525.430000", "unit" : "msec", "event" : "task-clock", "event-runtime" : 525430000, "pcnt-running" : 100.00}
{"counter-value" : "1234567890.000000", "unit" : "", "event" : "cycles", "event-runtime" : 525430000, "pcnt-running" : 100.00}
{"counter-value" : "543210000.000000", "unit" : "", "event" : "duration_time", "event-runtime" : 1, "pcnt-running" : 100.00}
```

`event-runtime` is the task-clock time in nanoseconds, and the tool events `duration_time`, `user_time` and `system_time` give nanoseconds with an `event-runtime` of 1. PET keeps every counter active for the whole run, so `pcnt-running` is always `100.00`. To get elapsed, user and sys times in JSON, name those tool events with `-e`.

### Events

`mperf` supports the following common hardware events, each name counts the same thing wherever it is available. Where Apple Silicon and Intel count something differently, each gets its own name. `mperf -l` shows what each name counts and the PMU event it uses on your machine.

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

Any event in your CPU's PMC database can also be named directly, e.g. `-e L1D_CACHE_WRITEBACK`. `mperf -l` lists them and names the database in use (the files are in `/usr/share/kpep/`).

Besides hardware events, mperf provides perf's software events `task-clock` (on-CPU time) and `page-faults` (or `faults`). These come from a kernel trace rather than the PMU, so they don't use a counter. It also provides the tool events `duration_time`, `user_time` and `system_time`, which report the elapsed, user and system times in nanoseconds. `user_time` and `system_time` are 0 when attached with `-p`.

### Differences from perf stat

| Feature                   | perf stat                        | mperf                                                                    |
|---------------------------|----------------------------------|--------------------------------------------------------------------------|
| Root                      | Depends on `perf_event_paranoid` | Always (`sudo` or setuid)                                                |
| More events than counters | Multiplexed and scaled           | Refused                                                                  |
| Child processes           | Counted by default               | Not counted (`--inherit` warns)                                          |
| `--control`               | Repeated `enable`/`disable`      | One window                                                               |
| Software/tool events      | Many                             | `task-clock`, `page-faults`, `duration_time`, `user_time`, `system_time` |
| Output                    | Text, JSON, CSV                  | Text, JSON                                                               |
| Not supported             |                                  | `-a`, `-C`, `-r`, `:u`/`:k` modifiers                                    |

### OCaml Library

An OCaml wrapper is provided for integration with OCaml benchmarking tooling.

```ocaml
open Mperf

let () =
  (* Needs root: run under sudo, or use a setuid mperf *)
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

## How It Works

mperf uses the private kpc and kperf frameworks, the same ones Instruments uses. kpc sets up the hardware counters and kperf samples them. Its **Profile Every Thread (PET)** mode samples every thread of the target process, so the main thread, OCaml domains and systhreads, and C pthreads are all covered the same way.

1. **Per-thread counters:** mperf sets up the requested events. The kernel keeps a running count for each thread, saving and restoring it as the thread moves on and off a CPU.
2. **Sampling:** a kernel timer fires every period (1 ms by default) and reads the counters of every thread in the process.
3. **Tracing:** each reading goes into the kernel's kdebug trace buffer, tagged with its thread ID, and mperf reads the buffer during the run.
4. **Aggregation:** at the end, mperf takes each thread's last reading minus its first and adds them up.

```
Thread 1: [sample_0] -------- [sample_1] -------- [sample_N]
Thread 2:      [sample_0] -------- [sample_1] -------- [sample_N]
Thread 3:           [sample_0] -------- [sample_1] -------- [sample_N]
...

Result = Σ (thread_last - thread_first) for all threads
```

The per-thread counters run continuously, so everything between a thread's first and last reading is counted exactly, with no multiplexing or scaling. Only the edges are lost: up to one period before a thread's first reading and after its last. A thread that lives less than one period may never be read, and a program that finishes within about two periods may have no readings at all. `-P MS` sets the period. A shorter period loses less at the edges and catches short-lived threads, but costs more overhead. For short benchmarks, running more iterations is usually better.

The counters run in both user and kernel mode, so counts include the kernel's work for the process's threads, such as syscalls and page faults. Child processes are not counted (see [#19](https://github.com/tmcgilchrist/mperf/issues/19)).

Each hardware event needs a counter of its own. Every CPU has a few fixed counters, which count only `cycles`, `instructions` and, on Intel, `ref-cycles`, and some configurable counters for every other event. mperf doesn't multiplex, so the events you name must fit:

| Architecture  | Fixed counters      | Configurable counters |
|---------------|---------------------|-----------------------|
| Apple Silicon | 2                   | 8                     |
| Intel         | 3, or 4 on Ice Lake | 4, or 8 on Ice Lake   |

mperf also takes at most 16 events in all, including software and tool events. It tracks up to 256 threads per run, warns if there are more, and doesn't count the extra threads.

## Permissions and Security

The kpc (kernel performance counters) APIs need root. XNU, the macOS kernel, enforces this through the `kpc_force_all_ctrs_set` sysctl:

```
$ ./mperf -e cycles -- echo hello
Error: Root privileges required (run with sudo)
```

mperf itself keeps root for the whole run. It programs the counters, reads the kernel trace throughout, and resets both on exit. The command it runs does not get root. It drops to the invoking user (`SUDO_UID` under sudo, or the real uid for a setuid install) before it starts, and the files named by `-o` and `--control` are opened as that user. Under `sudo`, `-p` can attach to any process, while a setuid install can attach only to your own processes.

Every run resets the system-wide kdebug and kperf state, ending any other tracing session (`fs_usage`, Instruments). mperf resets the counters and tracing on exit, Ctrl+C or SIGTERM, but not on SIGKILL. It uses Apple's private `kperf.framework` and `kperfdata.framework`, which are undocumented and could change with a macOS update.

## Known Issues

- **M4 MacBook Pro bug:** a kernel bug made `kpc_set_config` fail on some M4 MacBook Pro models. It appears to be fixed in macOS 15.4 and later.

## Credits

Based on [ibireme's kpc_demo.c](https://gist.github.com/ibireme/173517c208c7dc333ba962c1f0d67d12) (public domain).

PMC event documentation from:
- [jiegec/apple-pmu](https://github.com/jiegec/apple-pmu)
- [Apple Silicon CPU Optimization Guide](https://developer.apple.com/documentation/apple-silicon/cpu-optimization-guide)

## License

MIT
