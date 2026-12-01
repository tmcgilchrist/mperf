(** Apple Performance Counters interface for macOS

    This module provides a wrapper around the mperf CLI tool,
    giving OCaml programs access to hardware performance counters on
    macOS (Apple Silicon and Intel).

    The tool uses PET (Profile Every Thread) to accurately measure
    multi-threaded programs, including OCaml 5.x programs with multiple
    domains.

    {b Requirements:}
    - macOS (Apple Silicon or Intel)
    - The mperf binary installed
    - Root privileges (sudo)

    {b Example:}
    {[
      let () =
        match Mperf.run
          ~events:["cycles"; "instructions"; "l1d-load-misses"]
          ~sample_period_ms:1.0
          ["./benchmark"; "--iterations"; "1000"]
        with
        | Ok m ->
          Printf.printf "IPC: %.2f\n" (Mperf.get_ipc m);
          Printf.printf "Wall time: %.3f s\n"
            (Mperf.wall_time_seconds m)
        | Error e ->
          Printf.eprintf "Error: %s\n" (Mperf.string_of_error e)
    ]}
*)

(** Counter values as (name, value) pairs; task-clock is in ns *)
type counters = (string * int64) list

(** Timing information in nanoseconds *)
type time_info = {
  wall_ns : float;  (** Wall clock time *)
  user_ns : float;  (** User CPU time *)
  sys_ns : float;   (** System CPU time *)
}

(** Derived metrics computed from counter values *)
type derived_metrics = {
  ipc : float option;  (** Instructions per cycle *)
  cpi : float option;  (** Cycles per instruction *)
  ghz : float option;  (** Average clock while running: cycles per nanosecond
                           of user+sys CPU time *)
}

(** Result of a PMC measurement run *)
type measurement = {
  counters : counters;        (** Raw counter values (aggregated across all threads) *)
  time : time_info;           (** Timing information *)
  derived : derived_metrics;  (** Computed metrics *)
  exit_code : int;            (** Exit code of measured command *)
}

(** Possible errors *)
type error =
  | Not_root              (** Neither root nor a setuid-root mperf *)
  | Tool_not_found        (** mperf binary not found *)
  | Parse_error of string (** Failed to parse tool output *)
  | Command_failed of int (** Measured command failed *)
  | No_samples of string  (** No thread samples collected (program too short?) *)
  | Unknown of string     (** Other error *)

(** {1 Configuration} *)

(** Set the path to the mperf binary. The default is the first
    [mperf] on [PATH], else [/usr/local/bin/mperf]. *)
val set_tool_path : string -> unit

(** {1 Running measurements} *)

(** Run a command with PMC measurement using PET (Profile Every Thread).

    All threads in the target process are tracked and their counter
    values are aggregated into the result.

    @param events List of events to measure. Defaults to ["cycles"; "instructions"].
                  See {!section:events} for available events.
    @param sample_period_ms Sampling period in milliseconds. Default is 1.0ms.
                           Shorter periods catch short-lived threads but have more overhead.
    @param command The command and arguments to run.
    @return [Ok result] on success, [Error e] on failure.

    {b Note:} Requires root: run the caller under [sudo], or install the
    mperf binary setuid root. Either way the command runs as the
    invoking user, not as root.

    {b Multi-threading:} For OCaml 5.x programs with N domains, expect
    [mperf -v] to report about 2*N threads (each domain has 2 pthreads). *)
val run : ?events:string list -> ?sample_period_ms:float -> string list -> (measurement, error) result

(** {1 Accessing results} *)

(** Get a specific counter value by name *)
val get_counter : string -> measurement -> int64 option

(** Get instructions per cycle (computed if not in derived metrics) *)
val get_ipc : measurement -> float

(** Get wall clock time in seconds *)
val wall_time_seconds : measurement -> float

(** {1 Output} *)

(** Pretty-print a result *)
val pp_result : Format.formatter -> measurement -> unit

(** Convert an error to a human-readable string *)
val string_of_error : error -> string

(** {1:events Available Events}

    {2 mperf Event Names}

    Each name has one meaning and maps to the PMU event that counts exactly
    that, so some exist on only one architecture. [mperf -l] shows each
    name's meaning and the event it uses on this machine.

    Apple Silicon and Intel:
    - [cycles] - Core clock cycles while not halted
    - [instructions] - Retired instructions
    - [branches] - Retired branches, including calls and returns
    - [branch-misses] - Retired branches that were mispredicted
    - [l1d-load-misses] - Retired loads that missed the L1 data cache
    - [l1i-misses] - Instruction fetches that missed the L1 instruction cache

    Apple Silicon only:
    - [l1d-store-misses] - Retired stores that missed the L1 data cache
    - [l1d-tlb-misses] - Retired loads and stores that missed the L1 data TLB
    - [l1i-tlb-misses] - Instruction fetches that missed the L1 instruction TLB
    - [l2-dtlb-misses] - Loads and stores that missed the L2 TLB
    - [l2-itlb-misses] - Instruction fetches that missed the L2 TLB
    - [map-stalls] - Cycles the map unit was stalled, for any reason
    - [dispatch-stalls] - Cycles the map unit was stalled by dispatch back pressure

    Intel only:
    - [dtlb-load-walks] - Loads that completed a page walk
    - [dtlb-store-walks] - Stores that completed a page walk
    - [itlb-walks] - Instruction fetches that completed a page walk
    - [llc-misses] - Demand requests that missed the last-level (L3) cache
    - [ref-cycles] - Reference (TSC-rate) cycles while not halted

    {2 Raw Event Names}

    You can also use raw event names from the PMC database.
    Run [mperf --list] to see all available events
    for your specific CPU.

    The event database files are located at [/usr/share/kpep/].
    Run [mperf --list] to see all events for your CPU.

    {1:threading Threading Model}

    The tool uses PET (Profile Every Thread) to sample all threads:

    - A kernel timer fires every [sample_period_ms] milliseconds
    - On each tick, PMC values are recorded for all threads matching the target PID
    - The tool computes (last_sample - first_sample) for each thread
    - Results are summed across all threads

    For OCaml 5.x programs:
    - Each domain has 2 pthreads (domain thread + backup for systhreads)
    - [mperf -v] shows ~8 threads for a 4-domain program
    - Counter values represent total work across all domains
*)