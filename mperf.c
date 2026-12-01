/*
 * mperf: A perf stat-like tool for macOS (Apple Silicon and Intel)
 *
 * Uses PET (Profile Every Thread) for accurate per-process counter totals.
 * Correctly handles multi-threaded programs like OCaml 5.x with multiple
 * domains, each having multiple pthreads.
 *
 * Based on ibireme's kpc_demo.c (public domain)
 */

#include <stdio.h>
#include <ctype.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/kdebug.h>
#include <mach/mach_time.h>
#include <sys/event.h>
#include <sys/proc_info.h>
#include <libproc.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <getopt.h>
#include <signal.h>
#include <errno.h>
#include <locale.h>
#include <limits.h>
#include <poll.h>

typedef uint64_t u64;
typedef uint32_t u32;
typedef int32_t i32;
typedef size_t usize;

// ============================================================================
// KPC/KPERF Framework Types and Function Pointers
// ============================================================================

#define KPC_CLASS_FIXED              (0)
#define KPC_CLASS_CONFIGURABLE       (1)
#define KPC_CLASS_FIXED_MASK         (1u << KPC_CLASS_FIXED)
#define KPC_CLASS_CONFIGURABLE_MASK  (1u << KPC_CLASS_CONFIGURABLE)
#define KPC_MAX_COUNTERS             32

// kperf sampler bits
#define KPERF_SAMPLER_TH_INFO       (1U << 0)
#define KPERF_SAMPLER_TH_SNAPSHOT   (1U << 1)
#define KPERF_SAMPLER_KSTACK        (1U << 2)
#define KPERF_SAMPLER_USTACK        (1U << 3)
#define KPERF_SAMPLER_PMC_THREAD    (1U << 4)
#define KPERF_SAMPLER_PMC_CPU       (1U << 5)
#define KPERF_SAMPLER_PMC_CONFIG    (1U << 6)
#define KPERF_SAMPLER_MEMINFO       (1U << 7)
#define KPERF_SAMPLER_TH_SCHEDULING (1U << 8)
#define KPERF_SAMPLER_TH_DISPATCH   (1U << 9)
#define KPERF_SAMPLER_TK_SNAPSHOT   (1U << 10)
#define KPERF_SAMPLER_SYS_MEM       (1U << 11)
#define KPERF_SAMPLER_TH_INSCYC     (1U << 12)
#define KPERF_SAMPLER_TK_INFO       (1U << 13)

#define KPERF_ACTION_MAX (32)
#define KPERF_TIMER_MAX  (8)

typedef u64 kpc_config_t;

// kperf.framework functions
static int (*kpc_force_all_ctrs_get)(int *val_out);
static int (*kpc_force_all_ctrs_set)(int val);
static u32 (*kpc_get_counter_count)(u32 classes);
static u32 (*kpc_get_config_count)(u32 classes);
static int (*kpc_set_config)(u32 classes, kpc_config_t *config);
static int (*kpc_get_thread_counters)(u32 tid, u32 buf_count, u64 *buf);
static int (*kpc_set_counting)(u32 classes);
static int (*kpc_set_thread_counting)(u32 classes);

// kperf PET functions
static int (*kperf_action_count_set)(u32 count);
static int (*kperf_action_count_get)(u32 *count);
static int (*kperf_action_samplers_set)(u32 actionid, u32 sample);
static int (*kperf_action_samplers_get)(u32 actionid, u32 *sample);
static int (*kperf_action_filter_set_by_pid)(u32 actionid, i32 pid);
static int (*kperf_timer_count_set)(u32 count);
static int (*kperf_timer_count_get)(u32 *count);
static int (*kperf_timer_period_set)(u32 actionid, u64 tick);
static int (*kperf_timer_period_get)(u32 actionid, u64 *tick);
static int (*kperf_timer_action_set)(u32 actionid, u32 timerid);
static int (*kperf_timer_action_get)(u32 actionid, u32 *timerid);
static int (*kperf_timer_pet_set)(u32 timerid);
static int (*kperf_timer_pet_get)(u32 *timerid);
static int (*kperf_sample_set)(u32 enabled);
static int (*kperf_sample_get)(u32 *enabled);
static int (*kperf_reset)(void);
static u64 (*kperf_ns_to_ticks)(u64 ns);
static u64 (*kperf_ticks_to_ns)(u64 ticks);
static u64 (*kperf_tick_frequency)(void);

// kperfdata.framework types
typedef struct kpep_db kpep_db;
typedef struct kpep_config kpep_config;

// A PMU event from the PMC database.
typedef struct kpep_event {
    const char *name;
    const char *description;
    const char *errata;
    const char *alias;
    const char *fallback;
    u32 mask;
    uint8_t number;
    uint8_t umask;
    uint8_t reserved;
    uint8_t is_fixed;
} kpep_event;

// Expose db internals we need
typedef struct kpep_db_internal {
    const char *name;
    const char *cpu_id;
    const char *marketing_name;
    void *plist_data;
    void *event_map;
    kpep_event *event_arr;
    kpep_event **fixed_event_arr;
    void *alias_map;
    usize reserved_1;
    usize reserved_2;
    usize reserved_3;
    usize event_count;
    usize alias_count;
    usize fixed_counter_count;
    usize config_counter_count;
    usize power_counter_count;
    u32 architecture;
    u32 fixed_counter_bits;
    u32 config_counter_bits;
    u32 power_counter_bits;
} kpep_db_internal;

// kperfdata.framework functions
static int (*kpep_db_create)(const char *name, kpep_db **db_ptr);
static void (*kpep_db_free)(kpep_db *db);
static int (*kpep_db_name)(kpep_db *db, const char **name);
static int (*kpep_db_event)(kpep_db *db, const char *name, kpep_event **ev_ptr);
static int (*kpep_db_events_count)(kpep_db *db, usize *count);
static int (*kpep_db_events)(kpep_db *db, kpep_event **buf, usize buf_size);
static int (*kpep_config_create)(kpep_db *db, kpep_config **cfg_ptr);
static void (*kpep_config_free)(kpep_config *cfg);
static int (*kpep_config_add_event)(kpep_config *cfg, kpep_event **ev_ptr,
                                     u32 flag, u32 *err);
static int (*kpep_config_force_counters)(kpep_config *cfg);
static int (*kpep_config_kpc_classes)(kpep_config *cfg, u32 *classes_ptr);
static int (*kpep_config_kpc_count)(kpep_config *cfg, usize *count_ptr);
static int (*kpep_config_kpc_map)(kpep_config *cfg, usize *buf, usize buf_size);
static int (*kpep_config_kpc)(kpep_config *cfg, kpc_config_t *buf, usize buf_size);

// ============================================================================
// kdebug structures and constants
// ============================================================================

// On both arm64 and x86_64 macOS (LP64), kd_buf args are 64-bit.
// The arm64 headers use uint64_t and x86_64 headers uintptr_t (same size).
#if defined(__arm64__)
typedef uint64_t kd_buf_argtype;
#else
typedef uintptr_t kd_buf_argtype;
#endif

// One kdebug trace record (kd_buf in XNU).
typedef struct {
    uint64_t timestamp;
    kd_buf_argtype arg1;
    kd_buf_argtype arg2;
    kd_buf_argtype arg3;
    kd_buf_argtype arg4;
    kd_buf_argtype arg5;  // thread ID
    uint32_t debugid;
#if defined(__LP64__) || defined(__arm64__)
    uint32_t cpuid;
    kd_buf_argtype unused;
#endif
} kd_buf;

// A kdebug filter (kd_regtype in XNU).
typedef struct {
    unsigned int type;
    unsigned int value1;
    unsigned int value2;
    unsigned int value3;
    unsigned int value4;
} kd_regtype;

#define KDBG_CLASSTYPE   0x10000
#define KDBG_SUBCLSTYPE  0x20000
#define KDBG_RANGETYPE   0x40000
#define KDBG_TYPENONE    0x80000
#define KDBG_VALCHECK    0x00200000U

// kdebug class/subclass for kperf PMC data
/* #define DBG_PERF              6 */
#define PERF_KPC              6
#define PERF_KPC_DATA_THREAD  8

// task-clock and page-faults come from the same trace. A context switch is
// logged by the outgoing thread (arg5) and names the incoming one (arg2).
// stack_handoff() switches without a MACH_SCHED record, so it is needed too.
// A fault is logged by the faulting thread.
#define SCHED_SWITCH_EVENT    MACHDBG_CODE(DBG_MACH_SCHED, MACH_SCHED)
#define SCHED_HANDOFF_EVENT   MACHDBG_CODE(DBG_MACH_SCHED, MACH_STACK_HANDOFF)
#define VM_FAULT_EVENT        MACHDBG_CODE(DBG_MACH_VM, 2)  // vm_fault()

// KERN_KDGETBUF's reply (kbufinfo_t in XNU)
typedef struct {
    int nkdbufs;
    int nolog;
    unsigned int flags;
    int nkdthreads;
    int bufid;
} kd_bufinfo_t;

#define KDBG_WRAPPED 0x0008

// ============================================================================
// Framework Loading
// ============================================================================

#define KPERF_PATH     "/System/Library/PrivateFrameworks/kperf.framework/kperf"
#define KPERFDATA_PATH "/System/Library/PrivateFrameworks/kperfdata.framework/kperfdata"

static void *lib_kperf = NULL;
static void *lib_kperfdata = NULL;

// Load kperf and kperfdata and look up the functions mperf calls.
static bool load_frameworks(void) {
    lib_kperf = dlopen(KPERF_PATH, RTLD_LAZY);
    if (!lib_kperf) {
        fprintf(stderr, "Failed to load kperf.framework: %s\n", dlerror());
        return false;
    }

    lib_kperfdata = dlopen(KPERFDATA_PATH, RTLD_LAZY);
    if (!lib_kperfdata) {
        fprintf(stderr, "Failed to load kperfdata.framework: %s\n", dlerror());
        return false;
    }

    #define LOAD_SYM(lib, name) do { \
        name = dlsym(lib, #name); \
        if (!name) { \
            fprintf(stderr, "Failed to load symbol: %s\n", #name); \
            return false; \
        } \
    } while(0)

    // kperf symbols
    LOAD_SYM(lib_kperf, kpc_force_all_ctrs_get);
    LOAD_SYM(lib_kperf, kpc_force_all_ctrs_set);
    LOAD_SYM(lib_kperf, kpc_get_counter_count);
    LOAD_SYM(lib_kperf, kpc_get_config_count);
    LOAD_SYM(lib_kperf, kpc_set_config);
    LOAD_SYM(lib_kperf, kpc_get_thread_counters);
    LOAD_SYM(lib_kperf, kpc_set_counting);
    LOAD_SYM(lib_kperf, kpc_set_thread_counting);

    // kperf PET symbols
    LOAD_SYM(lib_kperf, kperf_action_count_set);
    LOAD_SYM(lib_kperf, kperf_action_count_get);
    LOAD_SYM(lib_kperf, kperf_action_samplers_set);
    LOAD_SYM(lib_kperf, kperf_action_samplers_get);
    LOAD_SYM(lib_kperf, kperf_action_filter_set_by_pid);
    LOAD_SYM(lib_kperf, kperf_timer_count_set);
    LOAD_SYM(lib_kperf, kperf_timer_count_get);
    LOAD_SYM(lib_kperf, kperf_timer_period_set);
    LOAD_SYM(lib_kperf, kperf_timer_period_get);
    LOAD_SYM(lib_kperf, kperf_timer_action_set);
    LOAD_SYM(lib_kperf, kperf_timer_action_get);
    LOAD_SYM(lib_kperf, kperf_timer_pet_set);
    LOAD_SYM(lib_kperf, kperf_timer_pet_get);
    LOAD_SYM(lib_kperf, kperf_sample_set);
    LOAD_SYM(lib_kperf, kperf_sample_get);
    LOAD_SYM(lib_kperf, kperf_reset);
    LOAD_SYM(lib_kperf, kperf_ns_to_ticks);
    LOAD_SYM(lib_kperf, kperf_ticks_to_ns);
    LOAD_SYM(lib_kperf, kperf_tick_frequency);

    // kperfdata symbols
    LOAD_SYM(lib_kperfdata, kpep_db_create);
    LOAD_SYM(lib_kperfdata, kpep_db_free);
    LOAD_SYM(lib_kperfdata, kpep_db_name);
    LOAD_SYM(lib_kperfdata, kpep_db_event);
    LOAD_SYM(lib_kperfdata, kpep_db_events_count);
    LOAD_SYM(lib_kperfdata, kpep_db_events);
    LOAD_SYM(lib_kperfdata, kpep_config_create);
    LOAD_SYM(lib_kperfdata, kpep_config_free);
    LOAD_SYM(lib_kperfdata, kpep_config_add_event);
    LOAD_SYM(lib_kperfdata, kpep_config_force_counters);
    LOAD_SYM(lib_kperfdata, kpep_config_kpc_classes);
    LOAD_SYM(lib_kperfdata, kpep_config_kpc_count);
    LOAD_SYM(lib_kperfdata, kpep_config_kpc_map);
    LOAD_SYM(lib_kperfdata, kpep_config_kpc);

    #undef LOAD_SYM
    return true;
}

// ============================================================================
// kdebug utilities
// ============================================================================

// Thin wrappers over the kdebug sysctls, returning sysctl's result.
static int kdebug_reset(void) {
    int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDREMOVE };
    return sysctl(mib, 3, NULL, NULL, NULL, 0);
}

static int kdebug_reinit(void) {
    int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDSETUP };
    return sysctl(mib, 3, NULL, NULL, NULL, 0);
}

static int kdebug_setreg(kd_regtype *kdr) {
    int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDSETREG };
    usize size = sizeof(kd_regtype);
    return sysctl(mib, 3, kdr, &size, NULL, 0);
}

static int kdebug_trace_setbuf(int nbufs) {
    int mib[4] = { CTL_KERN, KERN_KDEBUG, KERN_KDSETBUF, nbufs };
    return sysctl(mib, 4, NULL, NULL, NULL, 0);
}

static int kdebug_trace_enable(bool enable) {
    int mib[4] = { CTL_KERN, KERN_KDEBUG, KERN_KDENABLE, enable };
    return sysctl(mib, 4, NULL, 0, NULL, 0);
}

static int kdebug_trace_read(void *buf, usize len, usize *count) {
    if (count) *count = 0;
    if (!buf || !len) return -1;
    int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDREADTR };
    int ret = sysctl(mib, 3, buf, &len, NULL, 0);
    if (ret != 0) return ret;
    *count = len;
    return 0;
}

// The kernel overwrote events we had not read yet.
static bool kdebug_wrapped(void) {
    kd_bufinfo_t info = { 0 };
    usize size = sizeof(info);
    int mib[3] = { CTL_KERN, KERN_KDEBUG, KERN_KDGETBUF };
    return sysctl(mib, 3, &info, &size, NULL, 0) == 0 && (info.flags & KDBG_WRAPPED);
}

// Lightweight PET mode (not in framework, use sysctl directly)
static int kperf_lightweight_pet_set(u32 enabled) {
    return sysctlbyname("kperf.lightweight_pet", NULL, NULL, &enabled, 4);
}

// ============================================================================
// Event Names
// ============================================================================

// mperf's own event names. Each one means exactly what `meaning` says, and
// maps to the one PMU event per architecture that counts that. Where the two
// architectures count something different (Apple's L2 TLB misses are loads
// and stores together, Intel's page walks are split by loads and stores),
// each gets its own name, available only where it exists. Later entries in a
// list are the same counter under an older generation's name. The events are
// checked against the PMC databases in /usr/share/kpep: Apple's are the same
// on M1 to M4, Intel's cover Ivy Bridge to Ice Lake.
typedef struct {
    const char *name;
    const char *meaning;
    const char *arm64[3];
    const char *x86_64[3];
} event_alias_t;

static const event_alias_t builtin_aliases[] = {
    { "cycles", "Core clock cycles while not halted",
      { "FIXED_CYCLES" }, { "CPU_CLK_UNHALTED.THREAD" }},
    { "instructions", "Retired instructions",
      { "FIXED_INSTRUCTIONS" }, { "INST_RETIRED.ANY" }},
    { "branches", "Retired branches, including calls and returns",
      { "INST_BRANCH" }, { "BR_INST_RETIRED.ALL_BRANCHES" }},
    { "branch-misses", "Retired branches that were mispredicted",
      { "BRANCH_MISPRED_NONSPEC" }, { "BR_MISP_RETIRED.ALL_BRANCHES" }},
    { "l1d-load-misses", "Retired loads that missed the L1 data cache",
      { "L1D_CACHE_MISS_LD_NONSPEC" },
      { "MEM_LOAD_RETIRED.L1_MISS", "MEM_LOAD_UOPS_RETIRED.L1_MISS" }},
    { "l1i-misses", "Instruction fetches that missed the L1 instruction cache",
      { "L1I_CACHE_MISS_DEMAND" }, { "ICACHE_64B.IFTAG_MISS" }},

    // Apple Silicon only
    { "l1d-store-misses", "Retired stores that missed the L1 data cache",
      { "L1D_CACHE_MISS_ST_NONSPEC" }, { NULL }},
    { "l1d-tlb-misses", "Retired loads and stores that missed the L1 data TLB",
      { "L1D_TLB_MISS_NONSPEC" }, { NULL }},
    { "l1i-tlb-misses", "Instruction fetches that missed the L1 instruction TLB",
      { "L1I_TLB_MISS_DEMAND" }, { NULL }},
    { "l2-dtlb-misses", "Loads and stores that missed the L2 TLB",
      { "L2_TLB_MISS_DATA" }, { NULL }},
    { "l2-itlb-misses", "Instruction fetches that missed the L2 TLB",
      { "L2_TLB_MISS_INSTRUCTION" }, { NULL }},
    { "map-stalls", "Cycles the map unit was stalled, for any reason",
      { "MAP_STALL" }, { NULL }},
    { "dispatch-stalls", "Cycles the map unit was stalled by dispatch back pressure",
      { "MAP_STALL_DISPATCH" }, { NULL }},

    // Intel only
    { "dtlb-load-walks", "Loads that completed a page walk",
      { NULL },
      { "DTLB_LOAD_MISSES.WALK_COMPLETED", "DTLB_LOAD_MISSES.DEMAND_LD_WALK_COMPLETED" }},
    { "dtlb-store-walks", "Stores that completed a page walk",
      { NULL }, { "DTLB_STORE_MISSES.WALK_COMPLETED" }},
    { "itlb-walks", "Instruction fetches that completed a page walk",
      { NULL }, { "ITLB_MISSES.WALK_COMPLETED" }},
    { "llc-misses", "Demand requests that missed the last-level (L3) cache",
      { NULL }, { "LONGEST_LAT_CACHE.MISS" }},
    { "ref-cycles", "Reference (TSC-rate) cycles while not halted",
      { NULL }, { "CPU_CLK_UNHALTED.REF_TSC" }},
    { NULL, NULL, { NULL }, { NULL }}
};

#if defined(__arm64__)
#define ARCH_NAME "Apple Silicon"
#define ARCH_EVENTS(a) ((a)->arm64)
#else
#define ARCH_NAME "Intel"
#define ARCH_EVENTS(a) ((a)->x86_64)
#endif

// The mperf event name `name`, or NULL.
static const event_alias_t *find_alias(const char *name) {
    for (const event_alias_t *a = builtin_aliases; a->name; a++)
        if (strcasecmp(name, a->name) == 0) return a;
    return NULL;
}

// This machine's event for an mperf name, with its PMU name in `*used`.
static kpep_event *alias_event(kpep_db *db, const event_alias_t *a, const char **used) {
    kpep_event *ev = NULL;
    for (int i = 0; i < 3 && ARCH_EVENTS(a)[i]; i++) {
        if (kpep_db_event(db, ARCH_EVENTS(a)[i], &ev) == 0 && ev) {
            if (used) *used = ARCH_EVENTS(a)[i];
            return ev;
        }
    }
    return NULL;
}

// This machine's event for an mperf name or a raw PMU name, or NULL.
static kpep_event *find_event(kpep_db *db, const char *name) {
    const event_alias_t *a = find_alias(name);
    if (a) return alias_event(db, a, NULL);
    kpep_event *ev = NULL;
    if (kpep_db_event(db, name, &ev) == 0 && ev) return ev;
    return NULL;
}

// ============================================================================
// PMC State
// ============================================================================

#define MAX_EVENTS 10   // hardware counters
#define MAX_LISTED 16   // everything -e may name, software and tool events too

// perf's software events that mperf derives from the kernel trace, and its
// tool events, which are just the run's own times. Anything else is a PMC.
typedef enum {
    EVENT_PMC,
    EVENT_TASK_CLOCK,
    EVENT_PAGE_FAULTS,
    EVENT_DURATION_TIME,
    EVENT_USER_TIME,
    EVENT_SYSTEM_TIME
} event_kind_t;

// The units of each kind of event.
static const struct {
    const char *unit;  // the reported unit, "" for none
    double scale;      // raw value / scale is the reported value
    bool tool;
} event_units[] = {
    [EVENT_PMC]           = { "",     1,   false },  // PMU events
    [EVENT_TASK_CLOCK]    = { "msec", 1e6, false },  // ns on CPU
    [EVENT_PAGE_FAULTS]   = { "",     1,   false },  // page faults
    [EVENT_DURATION_TIME] = { "",     1,   true },   // ns elapsed
    [EVENT_USER_TIME]     = { "",     1,   true },   // ns of user CPU time
    [EVENT_SYSTEM_TIME]   = { "",     1,   true },   // ns of system CPU time
};

static const struct { const char *name; event_kind_t kind; } named_events[] = {
    { "task-clock",    EVENT_TASK_CLOCK },
    { "page-faults",   EVENT_PAGE_FAULTS },
    { "faults",        EVENT_PAGE_FAULTS },  // perf's alias
    { "duration_time", EVENT_DURATION_TIME },
    { "user_time",     EVENT_USER_TIME },
    { "system_time",   EVENT_SYSTEM_TIME },
    { NULL, EVENT_PMC }
};

// The kind of event `name` is, EVENT_PMC for anything not a perf event.
static event_kind_t event_kind(const char *name) {
    for (int i = 0; named_events[i].name; i++)
        if (strcmp(name, named_events[i].name) == 0) return named_events[i].kind;
    return EVENT_PMC;
}

// An event named with -e, and its value once counted.
typedef struct {
    const char *name;
    event_kind_t kind;
    kpep_event *event;   // EVENT_PMC only
    int pmc_index;       // EVENT_PMC only: position in the kpep config
    u64 value;
} configured_event_t;

// The events to count, the PMU config for them, and the results.
typedef struct {
    kpep_db *db;
    kpep_config *config;
    u32 classes;
    u32 counter_count;
    usize reg_count;
    kpc_config_t regs[KPC_MAX_COUNTERS];
    usize counter_map[KPC_MAX_COUNTERS];

    configured_event_t events[MAX_LISTED];
    int event_count;
    int pmc_count;
    bool count_faults;   // page-faults was asked for

    double wall_time_ns;
    double user_time_ns;
    double sys_time_ns;
    u64 task_clock_ns;   // always measured: it is every counter's event-runtime
    u64 page_faults;

    // -p target, or 0 when mperf launched the command itself
    pid_t attached_pid;
} pmc_state_t;

// Check for root, then open the PMC database and an empty counter config.
static bool pmc_init(pmc_state_t *state) {
    memset(state, 0, sizeof(*state));

    int force_ctrs = 0;
    if (kpc_force_all_ctrs_get(&force_ctrs)) {
        fprintf(stderr, "Error: Root privileges required (run with sudo)\n");
        return false;
    }

    if (kpep_db_create(NULL, &state->db) != 0) {
        fprintf(stderr, "Error: Failed to load PMC database\n");
        return false;
    }

    if (kpep_config_create(state->db, &state->config) != 0) {
        fprintf(stderr, "Error: Failed to create PMC config\n");
        return false;
    }

    if (kpep_config_force_counters(state->config) != 0) {
        fprintf(stderr, "Error: Failed to force counters\n");
        return false;
    }

    return true;
}

// Add a hardware counter to the kpep config. `listed` says whether it is
// reported, or only there so that PET has something to sample.
static bool pmc_add_counter(pmc_state_t *state, const char *name, bool listed) {
    if (state->pmc_count >= MAX_EVENTS) {
        fprintf(stderr, "Error: Too many hardware events (max %d)\n", MAX_EVENTS);
        return false;
    }

    kpep_event *ev = find_event(state->db, name);
    if (!ev) {
        const event_alias_t *a = find_alias(name);
        if (!a)
            fprintf(stderr, "Error: Unknown event '%s'\n", name);
        else if (!ARCH_EVENTS(a)[0])
            fprintf(stderr, "Error: %s is not available on %s\n", a->name, ARCH_NAME);
        else
            fprintf(stderr, "Error: %s is not available on this CPU (%s)\n",
                    a->name, ((kpep_db_internal *)state->db)->name);
        return false;
    }

    u32 err = 0;
    if (kpep_config_add_event(state->config, &ev, 0, &err) != 0) {
        kpep_db_internal *db_int = (kpep_db_internal *)state->db;
        fprintf(stderr, "Error: Failed to add event '%s' (conflict: 0x%x)\n", name, err);
        fprintf(stderr, "  This CPU has %zu fixed + %zu configurable counters\n",
                db_int->fixed_counter_count, db_int->config_counter_count);
        return false;
    }

    if (listed) {
        configured_event_t *e = &state->events[state->event_count++];
        e->name = name;
        e->kind = EVENT_PMC;
        e->event = ev;
        e->pmc_index = state->pmc_count;
    }
    state->pmc_count++;
    return true;
}

// Add an event named with -e, whether a PMC or a perf event.
static bool pmc_add_event(pmc_state_t *state, const char *name) {
    if (state->event_count >= MAX_LISTED) {
        fprintf(stderr, "Error: Too many events (max %d)\n", MAX_LISTED);
        return false;
    }

    event_kind_t kind = event_kind(name);
    if (kind == EVENT_PMC) return pmc_add_counter(state, name, true);

    configured_event_t *e = &state->events[state->event_count++];
    e->name = name;
    e->kind = kind;
    if (kind == EVENT_PAGE_FAULTS) state->count_faults = true;
    return true;
}

// Program the PMU with the events added so far.
static bool pmc_configure(pmc_state_t *state) {
    if (kpep_config_kpc_classes(state->config, &state->classes) != 0 ||
        kpep_config_kpc_count(state->config, &state->reg_count) != 0 ||
        kpep_config_kpc_map(state->config, state->counter_map, sizeof(state->counter_map)) != 0 ||
        kpep_config_kpc(state->config, state->regs, sizeof(state->regs)) != 0) {
        fprintf(stderr, "Error: Failed to get PMC configuration\n");
        return false;
    }

    if (kpc_force_all_ctrs_set(1) != 0) {
        fprintf(stderr, "Error: Failed to force counters\n");
        return false;
    }

    if ((state->classes & KPC_CLASS_CONFIGURABLE_MASK) && state->reg_count) {
        if (kpc_set_config(state->classes, state->regs) != 0) {
            fprintf(stderr, "Error: Failed to set PMC config\n");
            return false;
        }
    }

    state->counter_count = kpc_get_counter_count(state->classes);
    return true;
}

// Free the PMC database and config.
static void pmc_cleanup(pmc_state_t *state) {
    if (state->config) kpep_config_free(state->config);
    if (state->db) kpep_db_free(state->db);
}

// ============================================================================
// Thread tracking for PET aggregation
// ============================================================================

#define MAX_THREADS 256         /* This is probably enough for now. */

// A thread's first and last PET readings.
typedef struct {
    u32 tid;
    u64 timestamp_first;
    u64 timestamp_last;
    u64 counters_first[KPC_MAX_COUNTERS];
    u64 counters_last[KPC_MAX_COUNTERS];
    bool has_first;
    bool has_last;
} thread_data_t;

// The PET readings of every thread sampled.
typedef struct {
    thread_data_t threads[MAX_THREADS];
    int count;
} thread_tracker_t;

// The readings for thread `tid`, or NULL past MAX_THREADS.
static thread_data_t *tracker_get_or_create(thread_tracker_t *tracker, u32 tid) {
    for (int i = 0; i < tracker->count; i++) {
        if (tracker->threads[i].tid == tid) {
            return &tracker->threads[i];
        }
    }
    if (tracker->count >= MAX_THREADS) {
        fprintf(stderr, "Warning: Too many threads, some data may be lost\n");
        return NULL;
    }
    thread_data_t *t = &tracker->threads[tracker->count++];
    memset(t, 0, sizeof(*t));
    t->tid = tid;
    return t;
}

// ============================================================================
// task-clock and page-faults from the scheduler and VM trace
// ============================================================================

// The kdebug pid check cannot narrow these events to the target: exec gives the
// process a new proc struct without the flag, and scheduler events ignore it
// anyway. So time on CPU and faults are tallied per thread for the whole
// system, then summed over the threads PET sampled, which kperf's PID filter
// makes exactly the target's. A thread that lived less than one PET period
// and was never sampled is missed.
#define TRACE_MAX_CPUS  512
#define TID_BITS        17
#define TID_SLOTS       (1u << TID_BITS)

// A thread's time on CPU and faults, seen in the trace.
typedef struct {
    u64 tid;      // 0: empty slot
    u64 on_cpu;   // mach absolute time units
    u64 faults;
    bool target;
} tid_usage_t;

// Time on CPU and faults per thread, as a hash table keyed by thread ID.
typedef struct {
    tid_usage_t *slots;
    u64 cpu_tid[TRACE_MAX_CPUS];    // thread switched in last, per CPU
    u64 cpu_since[TRACE_MAX_CPUS];  // and when, 0 until the first switch
    bool full;
} usage_tracker_t;

// Probes are capped, so a table crowded with other processes' threads costs a
// bounded lookup rather than a scan of every slot.
#define TID_MAX_PROBES  256

// The slot for thread `tid`, claimed if new, or NULL if none is free.
static tid_usage_t *usage_get(usage_tracker_t *u, u64 tid) {
    if (tid == 0) return NULL;  // 0 marks an empty slot
    // Fibonacci hashing: multiply by 2^64 / golden ratio, keep the top bits.
    u64 h = (tid * 0x9E3779B97F4A7C15ull) >> (64 - TID_BITS);
    for (u64 i = 0; i < TID_MAX_PROBES; i++) {
        tid_usage_t *t = &u->slots[(h + i) & (TID_SLOTS - 1)];
        if (t->tid == tid) return t;
        if (t->tid == 0) {
            t->tid = tid;
            return t;
        }
    }
    u->full = true;
    return NULL;
}

// Tally a trace record as time on CPU, a page fault, or a PET sample.
static void usage_event(usage_tracker_t *u, const kd_buf *b) {
    u32 id = b->debugid & KDBG_EVENTID_MASK;
    tid_usage_t *t;

    if (id == SCHED_SWITCH_EVENT || id == SCHED_HANDOFF_EVENT) {
        u32 cpu = b->cpuid;
        if (cpu >= TRACE_MAX_CPUS) return;
        if (u->cpu_since[cpu] && u->cpu_tid[cpu] == b->arg5 &&
            (t = usage_get(u, b->arg5)))
            t->on_cpu += b->timestamp - u->cpu_since[cpu];
        u->cpu_tid[cpu] = b->arg2;
        u->cpu_since[cpu] = b->timestamp;
    } else if (id == VM_FAULT_EVENT) {
        if ((b->debugid & KDBG_FUNC_MASK) != DBG_FUNC_END && (t = usage_get(u, b->arg5)))
            t->faults++;
    } else if (id == KDBG_EVENTID(DBG_PERF, PERF_KPC, PERF_KPC_DATA_THREAD)) {
        if ((t = usage_get(u, b->arg5))) t->target = true;
    }
}

// Threads the target already has when counting starts are its own even if PET
// never samples them. The one that matters is a launched command's thread
// before exec: exec does its work, faults included, in that thread and then
// carries on in a new one.
#define PROC_PIDLISTTHREADIDS 28  // XNU's proc_info_private.h
#define MARK_MAX_THREADS 1024

static void usage_mark_threads(usage_tracker_t *u, pid_t pid) {
    u64 tids[MARK_MAX_THREADS];
    int n = proc_pidinfo(pid, PROC_PIDLISTTHREADIDS, 0, tids, sizeof(tids));
    for (int i = 0; i < n / (int)sizeof(u64); i++) {
        tid_usage_t *t = usage_get(u, tids[i]);
        if (t) t->target = true;
    }
}

// Credit each CPU's running thread up to `now`, the last read. Without this
// the slice still running when counting ends would be lost.
static void usage_close(usage_tracker_t *u, u64 now) {
    for (u32 cpu = 0; cpu < TRACE_MAX_CPUS; cpu++) {
        tid_usage_t *t;
        if (u->cpu_since[cpu] && now > u->cpu_since[cpu] &&
            (t = usage_get(u, u->cpu_tid[cpu])))
            t->on_cpu += now - u->cpu_since[cpu];
        u->cpu_since[cpu] = 0;
    }
}

// After lost records, who was on each CPU since when is unknown. Crediting
// the old switch-in would count the gap as time on CPU.
static void usage_forget_cpus(usage_tracker_t *u) {
    memset(u->cpu_since, 0, sizeof(u->cpu_since));
}

// Sum time on CPU and faults over the target's threads.
static void usage_totals(const usage_tracker_t *u, u64 *task_clock_ns, u64 *faults) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    u64 ticks = 0;
    *faults = 0;
    for (u64 i = 0; i < TID_SLOTS; i++) {
        if (!u->slots[i].target) continue;
        ticks += u->slots[i].on_cpu;
        *faults += u->slots[i].faults;
    }
    *task_clock_ns = (u64)((double)ticks * tb.numer / tb.denom);
}

// ============================================================================
// Signal handling for clean shutdown
// ============================================================================

static volatile sig_atomic_t g_interrupted = 0;

// Ask the run to stop (see the stages above run_with_pet).
static void sigint_handler(int sig) {
    (void)sig;
    g_interrupted = 1;
}

// Tear down kperf/kdebug kernel state
static void profiling_cleanup(void) {
    kdebug_trace_enable(0);
    kdebug_reset();
    kperf_sample_set(0);
    kperf_lightweight_pet_set(0);
    kpc_set_counting(0);
    kpc_set_thread_counting(0);
    kpc_force_all_ctrs_set(0);
}

// How the measured command finished.
typedef struct {
    bool counted;  // counting started, so there is a report to write
    bool reaped;   // status is real, else mperf failed first
    int status;    // the command's wait(2) status
} child_outcome_t;

// ============================================================================
// Privileges
// ============================================================================

// The user who mperf runs on behalf of. Programming the PMU needs root: the
// measured command, and every file opened by name, belong to the user who
// invoked mperf, whether root came from sudo or from a setuid install.
typedef struct {
    bool drop;         // drop root, false when root ran mperf directly
    bool setuid;       // setuid install: the real uid is the invoking user
    uid_t uid;         // the invoking user
    gid_t gid;         // and their primary group
    const char *name;  // sudo only, for initgroups(), NULL means no lookup
} invoker_t;

static invoker_t g_invoker;

// A non-negative decimal id. libc has no checked parse: atoi reports no
// errors, and macOS lacks strtonum.
static bool parse_id(const char *s, unsigned long *out) {
    char *end;
    errno = 0;
    *out = strtoul(s, &end, 10);
    // strtoul alone would accept leading space and a sign ("-1" wraps).
    return isdigit((unsigned char)*s) && !*end && !errno;
}

// Work out who invoked mperf, from a setuid install or from sudo.
static bool invoker_init(void) {
    if (getuid() != geteuid()) {
        g_invoker = (invoker_t){ .drop = true, .setuid = true,
                                 .uid = getuid(), .gid = getgid() };
        return true;
    }

    // Only trust SUDO_* when the real uid is root. Under a setuid install the
    // caller controls the environment, and that case was settled above.
    const char *su = getenv("SUDO_UID"), *sg = getenv("SUDO_GID");
    if (getuid() != 0 || !su || !sg) return true;

    unsigned long uid, gid;
    if (!parse_id(su, &uid) || !parse_id(sg, &gid)) {
        fprintf(stderr, "Error: malformed SUDO_UID/SUDO_GID\n");
        return false;
    }
    struct passwd *pw = getpwuid((uid_t)uid);
    g_invoker = (invoker_t){ .drop = uid != 0, .uid = (uid_t)uid, .gid = (gid_t)gid,
                             .name = pw ? strdup(pw->pw_name) : NULL };
    return true;
}

// Permanently become the invoking user.
static bool drop_privileges(void) {
    if (!g_invoker.drop) return true;

    if (!g_invoker.setuid) {
        int rc = g_invoker.name ? initgroups(g_invoker.name, (int)g_invoker.gid)
                                : setgroups(1, &g_invoker.gid);
        if (rc != 0) return false;
    }
    if (setgid(g_invoker.gid) != 0 || setuid(g_invoker.uid) != 0) return false;

    // setuid() as root sets the saved uid too. Make sure root is really gone.
    return setuid(0) != 0 && getuid() == g_invoker.uid && geteuid() == g_invoker.uid;
}

// open(2) a path the invoking user named, with the user's permissions, so a
// setuid mperf cannot be used to create or truncate files the user could not.
// Only the effective ids change, so root comes back afterwards. Under sudo the
// supplementary groups stay root's, which only matters to someone who is root.
static int open_as_invoker(const char *path, int flags, mode_t mode) {
    if (!g_invoker.drop) return open(path, flags, mode);

    gid_t egid = getegid();
    if (setegid(g_invoker.gid) != 0) return -1;
    if (seteuid(g_invoker.uid) != 0) {
        int err = errno;
        setegid(egid);
        errno = err;
        return -1;
    }
    int fd = open(path, flags, mode);
    int err = errno;
    if (seteuid(0) != 0 || setegid(egid) != 0) {
        // Without root back, teardown of the kernel state would fail later.
        perror("Error: cannot regain root after opening a file");
        exit(1);
    }
    errno = err;
    return fd;
}

// -p is refused for processes the invoking user could not ptrace themselves,
// mirroring perf's same-uid rule. Root, including via sudo, may attach anywhere.
static bool may_attach(pid_t pid) {
    struct proc_bsdinfo bi;
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, sizeof(bi)) != (int)sizeof(bi)) {
        fprintf(stderr, "Error: no such process: %d\n", pid);
        return false;
    }
    if (!g_invoker.setuid) return true;
    if (bi.pbi_uid != g_invoker.uid || bi.pbi_ruid != g_invoker.uid ||
        bi.pbi_svuid != g_invoker.uid || (bi.pbi_flags & PROC_FLAG_PSUGID)) {
        fprintf(stderr, "Error: process %d does not belong to you\n", pid);
        return false;
    }
    return true;
}

// ============================================================================
// Control protocol (perf stat --delay -1 --control)
// ============================================================================

// Implements some of perf's --control protocol for an armed start: block for "enable",
// set up, then answer "ack\n" once counting. A harness that already drives
// `perf stat --delay -1 --control fifo:ctl,ack` drives mperf the same way.
//
// Commands are read the way perf reads them (tools/perf/util/evlist.c,
// evlist__ctlfd_recv): a line ends at '\n', at '\0', or when nothing more is
// pending, so `echo -n enable > ctl` works. A command is matched by its
// prefix, so "enable cycles" counts as "enable". perf acknowledges every
// command it recognises except "snapshot", and so does mperf, while counting
// as well as before it starts. "disable" ends the counted window for good:
// PET cannot be paused and resumed, so a later "enable" is acknowledged but
// changes nothing. "evlist" and "stop" are acknowledged and otherwise ignored,
// as perf stat ignores them.
//
// Unlike perf, a command mperf launches is held until counting starts rather
// than started straight away with events disabled: threads it creates before
// PET is armed would never be counted.
#define CONTROL_LINE_MAX 128

// The --control channels, and a partly read command line.
typedef struct {
    int ctl_fd;   // -1 when there is no --control, or once it has closed
    int ack_fd;   // -1 when --control named no ack channel
    char buf[CONTROL_LINE_MAX];
    usize len;
    bool discarding;  // inside an overlong line, dropping it up to its end
} control_t;

// perf's control commands. mperf acts on enable and disable, warns about
// snapshot and unknown commands, and only acknowledges the rest.
typedef enum {
    CTL_UNSUPPORTED,  // not a perf command
    CTL_ENABLE,       // start counting
    CTL_DISABLE,      // stop counting, for good
    CTL_SNAPSHOT,     // not supported
    CTL_EVLIST,
    CTL_STOP,
    CTL_PING,
} control_cmd_t;

// A descriptor number given as fd:N must name a descriptor mperf inherited.
static bool parse_control_fd(const char *s, const char *spec, int *fd) {
    unsigned long v;
    if (!parse_id(s, &v) || v > INT_MAX) {
        fprintf(stderr, "Error: bad --control fd spec: %s\n", spec);
        return false;
    }
    if (fcntl((int)v, F_GETFD) == -1) {
        fprintf(stderr, "Error: --control fd %lu is not open\n", v);
        return false;
    }
    *fd = (int)v;
    return true;
}

// Open the channels a --control spec names.
static bool parse_control(const char *spec, control_t *c) {
    *c = (control_t){ .ctl_fd = -1, .ack_fd = -1 };
    char *copy = strdup(spec);
    if (!copy) return false;
    char *ack = strchr(copy, ',');
    if (ack) *ack++ = '\0';

    bool ok = false;
    if (strncmp(copy, "fifo:", 5) == 0) {
        // O_RDWR, as perf does: never blocks, and the fifo never reports EOF.
        c->ctl_fd = open_as_invoker(copy + 5, O_RDWR | O_CLOEXEC, 0);
        c->ack_fd = ack ? open_as_invoker(ack, O_WRONLY | O_CLOEXEC, 0) : -1;
        ok = c->ctl_fd >= 0 && (!ack || c->ack_fd >= 0);
        if (!ok) fprintf(stderr, "Error: cannot open --control fifo: %s\n", strerror(errno));
    } else if (strncmp(copy, "fd:", 3) == 0) {
        ok = parse_control_fd(copy + 3, spec, &c->ctl_fd) &&
             (!ack || parse_control_fd(ack, spec, &c->ack_fd));
    } else {
        fprintf(stderr, "Error: --control takes fifo:CTL[,ACK] or fd:CTL[,ACK]\n");
    }
    free(copy);
    return ok;
}

// perf writes sizeof(EVLIST_CTL_CMD_ACK_TAG), so its ack carries the NUL too.
static void control_ack(const control_t *c) {
    static const char ack[] = "ack\n";
    if (c->ack_fd >= 0 && write(c->ack_fd, ack, sizeof(ack)) != (ssize_t)sizeof(ack))
        perror("Warning: cannot write control ack");
}

// Next command into `line`: 1 for a line, 0 if non-blocking and none is
// pending, -1 on close, error, or a stop signal.
static int control_next(control_t *c, bool block, char *line) {
    for (;;) {
        // A complete line already buffered?
        char *end = NULL;
        for (usize i = 0; i < c->len; i++) {
            if (c->buf[i] == '\n' || c->buf[i] == '\0') { end = c->buf + i; break; }
        }
        if (end) {
            usize n = (usize)(end - c->buf);
            bool dropped = c->discarding;
            c->discarding = false;
            if (!dropped) {
                memcpy(line, c->buf, n);
                line[n] = '\0';
            }
            c->len -= n + 1;
            memmove(c->buf, end + 1, c->len);
            if (dropped || n == 0) continue;
            return 1;
        }
        if (c->len == sizeof(c->buf) - 1) {
            // Too long for any command: drop it, and the rest of it as it arrives.
            if (!c->discarding)
                fprintf(stderr, "Warning: ignoring overlong control command\n");
            c->discarding = true;
            c->len = 0;
        }

        if (c->ctl_fd < 0) return -1;

        // With a partial line buffered, only look for more that is already
        // pending: when there is none, the partial line is the command.
        struct pollfd pfd = { .fd = c->ctl_fd, .events = POLLIN };
        int r = poll(&pfd, 1, (block && c->len == 0) ? -1 : 0);
        if (r < 0) {
            if (errno == EINTR && !g_interrupted) continue;
            return -1;
        }
        if (r == 0) {
            if (c->len == 0) return 0;
            bool dropped = c->discarding;
            c->discarding = false;
            if (dropped) {
                c->len = 0;
                if (block) continue;
                return 0;
            }
            memcpy(line, c->buf, c->len);
            line[c->len] = '\0';
            c->len = 0;
            return 1;
        }

        ssize_t n = read(c->ctl_fd, c->buf + c->len, sizeof(c->buf) - 1 - c->len);
        if (n < 0 && errno == EINTR && !g_interrupted) continue;
        if (n <= 0) {
            // Closed (only an fd: channel can close). A last unterminated line
            // still counts, as it would for perf.
            c->ctl_fd = -1;
            if (c->len > 0 && !c->discarding) {
                memcpy(line, c->buf, c->len);
                line[c->len] = '\0';
                c->len = 0;
                return 1;
            }
            return -1;
        }
        c->len += (usize)n;
    }
}

// The command a control line starts with.
static control_cmd_t control_parse(const char *line) {
    static const struct { const char *tag; control_cmd_t cmd; } cmds[] = {
        { "enable", CTL_ENABLE }, { "disable", CTL_DISABLE },
        { "snapshot", CTL_SNAPSHOT }, { "evlist", CTL_EVLIST },
        { "stop", CTL_STOP }, { "ping", CTL_PING },
    };
    for (usize i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        if (strncmp(line, cmds[i].tag, strlen(cmds[i].tag)) == 0) return cmds[i].cmd;
    }
    return CTL_UNSUPPORTED;
}

// Acknowledge a command the way perf does. That is all there is to do for
// anything but "enable" and "disable".
static control_cmd_t control_handle(const control_t *c, const char *line) {
    control_cmd_t cmd = control_parse(line);
    switch (cmd) {
        case CTL_UNSUPPORTED:
            fprintf(stderr, "Warning: ignoring control command \"%s\"\n", line);
            break;
        case CTL_SNAPSHOT:
            fprintf(stderr, "Warning: control command \"snapshot\" is not supported\n");
            break;
        default:
            control_ack(c);
            break;
    }
    return cmd;
}

// Block until "enable", answering other commands meanwhile.
static bool control_wait_enable(control_t *c) {
    char line[CONTROL_LINE_MAX];
    for (;;) {
        if (control_next(c, true, line) < 0) {
            if (!g_interrupted)
                fprintf(stderr, "Error: control channel closed before \"enable\"\n");
            return false;
        }
        control_cmd_t cmd = control_parse(line);
        if (cmd == CTL_ENABLE) {
            // Acknowledged once counting has started, not now.
            if (line[strlen("enable")] != '\0')
                fprintf(stderr, "Warning: \"%s\": enabling every event, mperf cannot "
                                "enable them one at a time\n", line);
            return true;
        }
        control_handle(c, line);
    }
}

// ============================================================================
// PET-based measurement (accurate, multi-threaded)
// ============================================================================

// A run goes through these stages:
//
// 1. Hold: a launched command is forked and blocks on the sync pipe before
//    exec, so none of its threads start uncounted. An attached target (-p)
//    keeps running.
// 2. Wait: with --delay -1, nothing is set up until "enable" arrives.
// 3. Arm: start the counters, PET sampling and the kdebug trace, acknowledge
//    the controller, then close the sync pipe to release the command.
// 4. Count: every two periods, read the trace and handle control commands,
//    until the target exits or "disable" stops sampling.
// 5. Report: sum each thread's last reading minus its first, then reset the
//    kernel state.
//
// SIGINT and SIGTERM only set g_interrupted, which the loops check. The run
// then ends early, resets the kernel state and reports what it counted.
// SIGKILL cannot be caught and leaves sampling and tracing on, so main resets
// them before it configures anything.

// `exit_kq` is set in attach mode (-p): the target is not mperf's child, so its
// exit is watched through kqueue, which also fires while it is still an
// unreaped zombie of whoever does own it.
static bool run_with_pet(pmc_state_t *state, pid_t target_pid,
                         double sample_period_sec, bool verbose, int sync_fd,
                         int exit_kq, control_t *control,
                         child_outcome_t *outcome) {
    bool success = false;
    int ret;

    if (control->ctl_fd >= 0 && !control_wait_enable(control))
        goto fail_early;

    // Start counting
    if (kpc_set_counting(state->classes) != 0 ||
        kpc_set_thread_counting(state->classes) != 0) {
        fprintf(stderr, "Error: Failed to start counting\n");
        goto fail_early;
    }

    // CRITICAL: Allow counters to initialize (fixes intermittent zeros)
    // See: https://gist.github.com/ibireme/173517c208c7dc333ba962c1f0d67d12
    usleep(1000);

    // Set up kperf actions and timers
    u32 actionid = 1;
    u32 timerid = 1;

    if ((ret = kperf_action_count_set(KPERF_ACTION_MAX))) {
        fprintf(stderr, "Error: Failed to set action count: %d\n", ret);
        goto fail_early;
    }
    if ((ret = kperf_timer_count_set(KPERF_TIMER_MAX))) {
        fprintf(stderr, "Error: Failed to set timer count: %d\n", ret);
        goto fail_early;
    }
    if ((ret = kperf_action_samplers_set(actionid, KPERF_SAMPLER_PMC_THREAD))) {
        fprintf(stderr, "Error: Failed to set sampler type: %d\n", ret);
        goto fail_early;
    }
    if ((ret = kperf_action_filter_set_by_pid(actionid, target_pid))) {
        fprintf(stderr, "Error: Failed to set PID filter: %d\n", ret);
        goto fail_early;
    }

    // Set up timer for PET
    u64 tick = kperf_ns_to_ticks((u64)(sample_period_sec * 1e9));
    if ((ret = kperf_timer_period_set(actionid, tick))) {
        fprintf(stderr, "Error: Failed to set timer period: %d\n", ret);
        goto fail_early;
    }
    if ((ret = kperf_timer_action_set(actionid, timerid))) {
        fprintf(stderr, "Error: Failed to set timer action: %d\n", ret);
        goto fail_early;
    }
    if ((ret = kperf_timer_pet_set(timerid))) {
        fprintf(stderr, "Error: Failed to set timer PET: %d\n", ret);
        goto fail_early;
    }
    if ((ret = kperf_lightweight_pet_set(1))) {
        fprintf(stderr, "Error: Failed to set lightweight PET: %d\n", ret);
        goto fail_early;
    }
    if ((ret = kperf_sample_set(1))) {
        fprintf(stderr, "Error: Failed to start sampling: %d\n", ret);
        goto fail_early;
    }

    // Set up kdebug tracing
    if ((ret = kdebug_reset())) {
        fprintf(stderr, "Error: Failed to reset kdebug: %d\n", ret);
        goto fail_early;
    }

    int nbufs = 1000000;
    if ((ret = kdebug_trace_setbuf(nbufs))) {
        fprintf(stderr, "Error: Failed to set kdebug buffer: %d\n", ret);
        goto fail_early;
    }
    if ((ret = kdebug_reinit())) {
        fprintf(stderr, "Error: Failed to init kdebug: %d\n", ret);
        goto fail_early;
    }

    // Keep exactly four event IDs, the most the kernel matches: PMC thread
    // data, the two kinds of context switch, and faults when they are counted
    // (otherwise PMC data again). Fault records dominate a fault-heavy program's
    // trace, which is why they are left out unless asked for.
    kd_regtype kdr = { 0 };
    kdr.type = KDBG_VALCHECK;
    kdr.value1 = KDBG_EVENTID(DBG_PERF, PERF_KPC, PERF_KPC_DATA_THREAD);
    kdr.value2 = SCHED_SWITCH_EVENT;
    kdr.value3 = SCHED_HANDOFF_EVENT;
    kdr.value4 = state->count_faults ? VM_FAULT_EVENT : kdr.value1;
    if ((ret = kdebug_setreg(&kdr))) {
        fprintf(stderr, "Error: Failed to set kdebug filter: %d\n", ret);
        goto fail_early;
    }
    // Allocated before the command is released, so a failure leaves it unrun.
    usize buf_capacity = nbufs * 2;
    kd_buf *buf_storage = malloc(sizeof(kd_buf) * buf_capacity);
    usage_tracker_t usage = { .slots = calloc(TID_SLOTS, sizeof(tid_usage_t)) };
    if (!buf_storage || !usage.slots) {
        fprintf(stderr, "Error: Failed to allocate trace buffers\n");
        free(buf_storage);
        free(usage.slots);
        goto fail_early;
    }
    kd_buf *buf_cur = buf_storage;
    kd_buf *buf_end = buf_storage + buf_capacity;

    if ((ret = kdebug_trace_enable(1))) {
        fprintf(stderr, "Error: Failed to enable kdebug: %d\n", ret);
        free(buf_storage);
        free(usage.slots);
        goto fail_early;
    }
    usage_mark_threads(&usage, target_pid);

    // Counting: the controller may release its target now.
    outcome->counted = true;
    control_ack(control);

    // NOW let the child process start executing
    // Closing the write end of the pipe unblocks the child's read()
    if (sync_fd >= 0) {
        close(sync_fd);
        sync_fd = -1;
    }

    usize total_raw_samples = 0;
    usize total_filtered_samples = 0;
    bool wrapped = false;
    u64 last_read = 0;  // mach time, the clock kdebug timestamps use

    // Record start time
    struct timeval wall_start, wall_end;
    struct rusage usage_start, usage_end;
    gettimeofday(&wall_start, NULL);
    getrusage(RUSAGE_CHILDREN, &usage_start);

    // Wait for child and collect samples
    int status = 0;
    bool window_open = true;  // counting, until "disable" or the target exits
    bool aborted = false;     // stop, and throw away everything counted
    while (1) {
        usleep((useconds_t)(sample_period_sec * 1e6 * 2));

        if (g_interrupted) break;

        // Commands sent while counting. "disable" stops sampling before it is
        // acknowledged, and its window gets one last read below.
        bool closing = false;
        if (control->ctl_fd >= 0) {
            char line[CONTROL_LINE_MAX];
            while (control_next(control, false, line) > 0) {
                control_cmd_t cmd = control_parse(line);
                if (cmd == CTL_DISABLE && window_open) {
                    kperf_sample_set(0);
                    gettimeofday(&wall_end, NULL);
                    window_open = false;
                    closing = true;
                } else if (cmd == CTL_ENABLE && !window_open) {
                    fprintf(stderr, "Warning: counting cannot restart after \"disable\"\n");
                }
                control_handle(control, line);
            }
        }

        // Check if child exited. An attached target's status belongs to its
        // own parent, so like perf stat -p we report 0 for it.
        pid_t result = 0;
        if (exit_kq >= 0) {
            struct kevent ev;
            struct timespec zero = { 0, 0 };
            int n = kevent(exit_kq, NULL, 0, &ev, 1, &zero);
            if (n < 0) {
                result = -1;
            } else if (n > 0 && (ev.flags & EV_ERROR)) {
                fprintf(stderr, "Error: lost track of pid %d: %s\n",
                        target_pid, strerror((int)ev.data));
                aborted = true;
                break;
            } else if (n > 0 && (ev.fflags & NOTE_EXIT)) {
                result = target_pid;
            } else if (n > 0 && (ev.fflags & NOTE_EXEC) && g_invoker.setuid &&
                       !may_attach(target_pid)) {
                // The target became a program the user may not measure, such
                // as a setuid binary: none of what was counted can be shown.
                fprintf(stderr, "Error: pid %d ran a program you may not measure\n",
                        target_pid);
                aborted = true;
                break;
            }
        } else {
            result = waitpid(target_pid, &status, WNOHANG);
        }
        if (result == -1 && errno != EINTR) break;
        if (result == target_pid) {
            outcome->reaped = true;
            outcome->status = status;
            // Child exited, do one more read then stop
            if (window_open) usleep((useconds_t)(sample_period_sec * 1e6));
        }

        // After "disable" there is nothing more to read, so wait for the exit.
        if (!window_open && !closing) {
            if (result == target_pid) break;
            continue;
        }

        // Expand buffer if needed
        if (buf_end - buf_cur < nbufs) {
            usize new_capacity = buf_capacity * 2;
            kd_buf *new_buf = realloc(buf_storage, sizeof(kd_buf) * new_capacity);
            if (!new_buf) {
                fprintf(stderr, "Error: Failed to expand buffer\n");
                break;
            }
            buf_cur = new_buf + (buf_cur - buf_storage);
            buf_end = new_buf + new_capacity;
            buf_storage = new_buf;
            buf_capacity = new_capacity;
        }

        // Read trace data. A read clears the wrapped flag, so check it first.
        usize count = 0;
        if (kdebug_wrapped()) {
            wrapped = true;
            usage_forget_cpus(&usage);
        }
        kdebug_trace_read(buf_cur, sizeof(kd_buf) * nbufs, &count);
        last_read = mach_absolute_time();
        total_raw_samples += count;

        // Tally the scheduler and VM events, and keep the PMC thread data
        kd_buf *write_ptr = buf_cur;
        for (kd_buf *buf = buf_cur, *end = buf_cur + count; buf < end; buf++) {
            usage_event(&usage, buf);
            u32 debugid = buf->debugid;
            u32 cls = KDBG_EXTRACT_CLASS(debugid);
            u32 subcls = KDBG_EXTRACT_SUBCLASS(debugid);
            u32 code = KDBG_EXTRACT_CODE(debugid);

            if (cls == DBG_PERF && subcls == PERF_KPC && code == PERF_KPC_DATA_THREAD) {
                *write_ptr++ = *buf;
                total_filtered_samples++;
            }
        }
        buf_cur = write_ptr;

        if (result == target_pid) break;
    }

    // After "disable", wall_end is already set. User and sys time still
    // cover the whole command.
    if (window_open) gettimeofday(&wall_end, NULL);
    getrusage(RUSAGE_CHILDREN, &usage_end);

    // A stopped run has nothing that may be reported.
    if (aborted) {
        outcome->counted = false;
        free(buf_storage);
        free(usage.slots);
        goto cleanup;
    }

    // Process collected samples
    thread_tracker_t tracker = { 0 };

    for (kd_buf *buf = buf_storage; buf < buf_cur; buf++) {
        u32 func = buf->debugid & KDBG_FUNC_MASK;
        if (func != DBG_FUNC_START) continue;

        u32 tid = (u32)buf->arg5;
        if (!tid) continue;

        // Read counter values (may span multiple kd_buf entries)
        u32 ci = 0;
        u64 counters[KPC_MAX_COUNTERS] = { 0 };
        counters[ci++] = buf->arg1;
        counters[ci++] = buf->arg2;
        counters[ci++] = buf->arg3;
        counters[ci++] = buf->arg4;

        if (ci < state->counter_count) {
            for (kd_buf *buf2 = buf + 1; buf2 < buf_cur && ci < state->counter_count; buf2++) {
                u32 tid2 = (u32)buf2->arg5;
                if (tid2 != tid) break;
                u32 func2 = buf2->debugid & KDBG_FUNC_MASK;
                if (func2 == DBG_FUNC_START) break;

                if (ci < state->counter_count) counters[ci++] = buf2->arg1;
                if (ci < state->counter_count) counters[ci++] = buf2->arg2;
                if (ci < state->counter_count) counters[ci++] = buf2->arg3;
                if (ci < state->counter_count) counters[ci++] = buf2->arg4;
            }
        }

        if (ci < state->counter_count) continue;  // Incomplete sample

        // Update thread tracker
        thread_data_t *td = tracker_get_or_create(&tracker, tid);
        if (!td) continue;

        if (!td->has_first) {
            td->timestamp_first = buf->timestamp;
            memcpy(td->counters_first, counters, sizeof(counters));
            td->has_first = true;
        }
        td->timestamp_last = buf->timestamp;
        memcpy(td->counters_last, counters, sizeof(counters));
        td->has_last = true;
    }

    free(buf_storage);

    if (last_read) usage_close(&usage, last_read);
    usage_totals(&usage, &state->task_clock_ns, &state->page_faults);
    free(usage.slots);
    if (wrapped)
        fprintf(stderr, "Warning: the kernel trace buffer wrapped; counts are inaccurate\n");
    if (usage.full)
        fprintf(stderr, "Warning: too many threads in the system to track task-clock\n");

    // Aggregate across all threads
    u64 total_counters[KPC_MAX_COUNTERS] = { 0 };
    int threads_with_data = 0;

    for (int i = 0; i < tracker.count; i++) {
        thread_data_t *td = &tracker.threads[i];
        // Need at least 2 different samples (first != last timestamps)
        if (!td->has_first) continue;
        if (td->timestamp_last == td->timestamp_first) continue;  // Only one sample

        threads_with_data++;
        for (u32 c = 0; c < state->counter_count; c++) {
            total_counters[c] += td->counters_last[c] - td->counters_first[c];
        }
    }

    // Verbose diagnostic output
    if (verbose) {
        fprintf(stderr, "Raw kdebug samples: %zu\n", total_raw_samples);
        fprintf(stderr, "Filtered PMC samples: %zu\n", total_filtered_samples);
        fprintf(stderr, "Threads found: %d\n", tracker.count);
        fprintf(stderr, "Threads with valid data: %d\n", threads_with_data);
        fprintf(stderr, "Counter count: %u\n", state->counter_count);
        fprintf(stderr, "Counter map: ");
        for (int i = 0; i < state->pmc_count; i++) {
            fprintf(stderr, "%zu ", state->counter_map[i]);
        }
        fprintf(stderr, "\n");
    }

    if (threads_with_data == 0 && verbose) {
        fprintf(stderr, "Warning: No valid thread samples collected!\n");
        if (total_filtered_samples == 0) {
            fprintf(stderr, "  -> No PMC thread data in kdebug trace.\n");
            fprintf(stderr, "  -> Check if the target process ran too quickly.\n");
        }
    }

    // Map counter values to events
    for (int i = 0; i < state->event_count; i++) {
        if (state->events[i].kind != EVENT_PMC) continue;
        usize idx = state->counter_map[state->events[i].pmc_index];
        state->events[i].value = total_counters[idx];
    }

    // Compute times
    state->wall_time_ns =
        (wall_end.tv_sec - wall_start.tv_sec) * 1e9 +
        (wall_end.tv_usec - wall_start.tv_usec) * 1e3;

    struct timeval user_diff, sys_diff;
    timersub(&usage_end.ru_utime, &usage_start.ru_utime, &user_diff);
    timersub(&usage_end.ru_stime, &usage_start.ru_stime, &sys_diff);

    // RUSAGE_CHILDREN says nothing about a process we did not fork, so an
    // attached run has no user/sys time. perf stat -p prints no user/sys
    // lines either, and its user_time and system_time events read 0.
    if (exit_kq < 0) {
        state->user_time_ns = user_diff.tv_sec * 1e9 + user_diff.tv_usec * 1e3;
        state->sys_time_ns = sys_diff.tv_sec * 1e9 + sys_diff.tv_usec * 1e3;
    }

    for (int i = 0; i < state->event_count; i++) {
        configured_event_t *e = &state->events[i];
        switch (e->kind) {
            case EVENT_PMC:           break;
            case EVENT_TASK_CLOCK:    e->value = state->task_clock_ns; break;
            case EVENT_PAGE_FAULTS:   e->value = state->page_faults; break;
            case EVENT_DURATION_TIME: e->value = (u64)state->wall_time_ns; break;
            case EVENT_USER_TIME:     e->value = (u64)state->user_time_ns; break;
            case EVENT_SYSTEM_TIME:   e->value = (u64)state->sys_time_ns; break;
        }
    }

    // Measurement itself succeeded. Whether the command did is the caller's
    // business, and is reported through the exit status rather than folded in.
    success = outcome->reaped;

cleanup:
    profiling_cleanup();
    return success;

fail_early:
    // As perf stat does when no event can be counted, the command never runs.
    if (sync_fd >= 0) {
        kill(target_pid, SIGKILL);
        close(sync_fd);
        waitpid(target_pid, NULL, 0);
    }
    profiling_cleanup();
    return false;
}

// SIGTERM is how a harness stops a tool. It gets the same cleanup as Ctrl+C,
// or the kernel would be left with PET sampling and the counters configured.
static void install_stop_handlers(struct sigaction old[2]) {
    struct sigaction sa = { .sa_handler = sigint_handler };
    sigaction(SIGINT, &sa, &old[0]);
    sigaction(SIGTERM, &sa, &old[1]);
}

// Put back the handlers install_stop_handlers replaced.
static void restore_stop_handlers(const struct sigaction old[2]) {
    sigaction(SIGINT, &old[0], NULL);
    sigaction(SIGTERM, &old[1], NULL);
}

// Launch argv held at exec, then count it with run_with_pet.
static bool run_command_pet(pmc_state_t *state, char **argv, double sample_period,
                            bool verbose, control_t *control,
                            child_outcome_t *outcome) {
    outcome->reaped = false;
    outcome->status = 0;

    // Create a pipe for synchronization
    // Parent will set up profiling, then close the write end
    // Child will wait for read end to close before exec'ing
    int sync_pipe[2];
    if (pipe(sync_pipe) < 0) {
        perror("pipe");
        return false;
    }

    // Fork child
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        close(sync_pipe[0]);
        close(sync_pipe[1]);
        return false;
    }

    if (pid == 0) {
        // Child: because the PMU is processed via the parent, the command runs as the
        // invoking user rather than as root.
        signal(SIGPIPE, SIG_DFL);  // mperf ignores it but the command must not
        if (!drop_privileges()) {
            perror("mperf: cannot drop privileges");
            _exit(126);
        }

        // Wait for parent to set up profiling
        close(sync_pipe[1]);  // Close write end

        // Block until parent closes its write end
        char dummy;
        (void)read(sync_pipe[0], &dummy, 1);
        close(sync_pipe[0]);

        // Now exec the command
        execvp(argv[0], argv);
        perror("execvp");
        _exit(127);
    }

    // Parent: set up profiling infrastructure BEFORE letting child run
    close(sync_pipe[0]);  // Close read end

    // Install signal handlers so Ctrl+C cleans up kernel profiling state
    g_interrupted = 0;
    struct sigaction old_sa[2];
    install_stop_handlers(old_sa);

    bool result = run_with_pet(state, pid, sample_period, verbose, sync_pipe[1],
                               -1, control, outcome);

    restore_stop_handlers(old_sa);

    if (g_interrupted) {
        fprintf(stderr, "\nInterrupted\n");
        // Reap the child if still running, so its status is still reportable
        kill(pid, SIGTERM);
        int status = 0;
        if (waitpid(pid, &status, 0) == pid) {
            outcome->reaped = true;
            outcome->status = status;
        }
    }

    return result;
}

// ============================================================================
// Output Formatting
// ============================================================================

// The report format, text or JSON (-j).
typedef enum {
    OUTPUT_TEXT,
    OUTPUT_JSON
} output_format_t;

// The metric perf 6.x prints beside a counter in text output: GHz on cycles,
// insn per cycle on instructions (tools/perf/util/stat-shadow.c, print_cycles
// and print_instructions). `fmt` is perf's format for the value. perf 7.0
// prints no metric for events named with -e, in text or JSON, and mperf's JSON
// follows 7.0.
//
// GHz divides by task-clock, which is CPU time, not wall time: an N-threaded
// program accumulates cycles on N cores at once, so wall time would report N
// times the real clock. As in perf, it needs task-clock among the events.
//
// METRIC_UNAVAILABLE is perf's case where it names the unit but has no value,
// and leaves the column blank.
typedef enum {
    METRIC_NONE,         // perf prints no metric beside this counter
    METRIC_UNAVAILABLE,  // perf names the unit but has no value for it
    METRIC_OK
} metric_status_t;

// The metric to print beside counter `name`.
static metric_status_t event_metric(pmc_state_t *state, const char *name,
                                    double *value_out, const char **fmt_out,
                                    const char **unit_out) {
    u64 cycles = 0, instructions = 0;
    double task_clock_ns = 0;
    for (int i = 0; i < state->event_count; i++) {
        if (strcasecmp(state->events[i].name, "cycles") == 0)
            cycles = state->events[i].value;
        if (strcasecmp(state->events[i].name, "instructions") == 0)
            instructions = state->events[i].value;
        if (state->events[i].kind == EVENT_TASK_CLOCK)
            task_clock_ns = (double)state->events[i].value;
    }

    *value_out = 0.0;

    // perf guards this on `cycles && nsecs`.
    if (strcasecmp(name, "cycles") == 0) {
        *fmt_out = "%8.3f";
        *unit_out = "GHz";
        if (cycles == 0 || task_clock_ns <= 0) return METRIC_UNAVAILABLE;
        // Cycles per nanosecond is already GHz.
        *value_out = (double)cycles / task_clock_ns;
        return METRIC_OK;
    }

    // perf guards this on the cycles counter alone, so asking for
    // instructions without cycles yields the unit with no value.
    if (strcasecmp(name, "instructions") == 0) {
        *fmt_out = "%7.2f ";
        *unit_out = "insn per cycle";
        if (cycles == 0) return METRIC_UNAVAILABLE;
        *value_out = (double)instructions / cycles;
        return METRIC_OK;
    }

    return METRIC_NONE;
}

// Write the report in perf stat's text format.
static void output_text(pmc_state_t *state, char **cmd, FILE *out) {
    // Header mirrors perf stat's
    if (state->attached_pid > 0) {
        fprintf(out, "\n Performance counter stats for process id '%d'",
                state->attached_pid);
    } else {
        fprintf(out, "\n Performance counter stats for '");
        for (int i = 0; cmd[i]; i++)
            fprintf(out, "%s%s", i ? " " : "", cmd[i]);
        fprintf(out, "'");
    }
    fprintf(out, ":\n\n");

    for (int i = 0; i < state->event_count; i++) {
        configured_event_t *e = &state->events[i];
        // An event with a unit is shown scaled, with the unit before the name.
        const char *unit_name = event_units[e->kind].unit;
        if (*unit_name)
            fprintf(out, "  %'15.2f %s  %-24s",
                    e->value / event_units[e->kind].scale, unit_name, e->name);
        else
            fprintf(out, "  %'20llu  %-24s", (unsigned long long)e->value, e->name);

        // perf lays the metric out as " # ", the value, a space, then the unit.
        // The widths come from its format strings, so the columns line up.
        double value;
        const char *fmt, *unit;
        if (event_metric(state, e->name, &value, &fmt, &unit) == METRIC_OK) {
            fprintf(out, "  # ");
            fprintf(out, fmt, value);
            fprintf(out, " %s", unit);
        }
        fprintf(out, "\n");
    }

    fprintf(out, "\n");
    fprintf(out, " %17.9f seconds time elapsed\n", state->wall_time_ns / 1e9);
    fprintf(out, "\n");
    if (state->attached_pid == 0) {
        fprintf(out, " %17.9f seconds user\n", state->user_time_ns / 1e9);
        fprintf(out, " %17.9f seconds sys\n", state->sys_time_ns / 1e9);
        fprintf(out, "\n");
    }
}

// perf stat --json emits newline-delimited JSON: one object per event, no
// enclosing array, no footer. The objects below (wrapped here, one line each
// in the output) are field for field what perf 7.0 writes for events named
// with -e, so a parser built for `perf stat --json` reads them unchanged:
//
//   {"counter-value" : "0.770947", "unit" : "msec", "event" : "task-clock",
//    "event-runtime" : 770947, "pcnt-running" : 100.00}
//   {"counter-value" : "3650166.000000", "unit" : "", "event" : "cycles",
//    "event-runtime" : 770947, "pcnt-running" : 100.00}
//   {"counter-value" : "1002571504.000000", "unit" : "", "event" : "duration_time",
//    "event-runtime" : 1, "pcnt-running" : 100.00}
//
// event-runtime is how long the counter ran, in ns, which for a per-task
// counter is the task's time on CPU: task-clock. Tool events report 1. PET
// keeps every requested counter physically active for the whole run (there is
// no multiplexing, hence the hard limit of 10 events), so the running
// percentage is always 100. The elapsed/user/sys times come only as the tool
// events duration_time, user_time and system_time, as in perf.
static void output_json(pmc_state_t *state, FILE *out) {
    for (int i = 0; i < state->event_count; i++) {
        configured_event_t *e = &state->events[i];
        double value = e->value / event_units[e->kind].scale;
        const char *unit = event_units[e->kind].unit;
        u64 runtime = event_units[e->kind].tool ? 1 : state->task_clock_ns;

        fprintf(out, "{\"counter-value\" : \"%f\", \"unit\" : \"%s\", \"event\" : \"%s\", "
                     "\"event-runtime\" : %llu, \"pcnt-running\" : 100.00}\n",
                value, unit, e->name, (unsigned long long)runtime);
    }
}

// ============================================================================
// CLI Interface
// ============================================================================

// perf stat takes a comma-separated list as well as repeated -e flags, and
// harnesses tend to build one string from a list of events. Tokens point into
// a copy that deliberately outlives this call: `events` holds them until the
// PMU config is built. Empty tokens are skipped, so a trailing comma is fine.
static bool add_event_list(const char *spec, const char **events, int *count) {
    char *copy = strdup(spec);
    if (!copy) {
        fprintf(stderr, "Error: out of memory\n");
        return false;
    }

    for (char *tok = strtok(copy, ","); tok; tok = strtok(NULL, ",")) {
        if (*tok == '\0') continue;
        if (*count >= MAX_LISTED) {
            fprintf(stderr, "Too many events (max %d)\n", MAX_LISTED);
            return false;
        }
        events[(*count)++] = tok;
    }

    return true;
}

// The mperf names available on Apple Silicon, Intel, or both, as an indented,
// wrapped list for the help text.
static void print_names(bool arm64, bool x86_64) {
    int col = 0;
    for (const event_alias_t *a = builtin_aliases; a->name; a++) {
        if ((a->arm64[0] != NULL) != arm64 || (a->x86_64[0] != NULL) != x86_64) continue;
        int len = (int)strlen(a->name);
        if (col == 0) {
            col = fprintf(stderr, "    %s", a->name);
        } else if (col + 2 + len > 74) {
            fprintf(stderr, ",\n");
            col = fprintf(stderr, "    %s", a->name);
        } else {
            col += fprintf(stderr, ", %s", a->name);
        }
    }
    fprintf(stderr, "\n");
}

// Print the help text.
static void usage(const char *prog) {
    fprintf(stderr,
        "Usage: sudo %s [options] -- command [args...]\n"
        "       sudo %s [options] -p PID\n"
        "\n"
        "Options:\n"
        "  -e, --event EVENT[,EVENT...]\n"
        "                       Events to measure (can repeat; at most 10\n"
        "                       hardware events, 16 in all)\n"
        "  -j, --json           Output newline-delimited JSON, one object per\n"
        "                       event, as perf stat --json does\n"
        "  -o, --output FILE    Write the report to FILE instead of stderr\n"
        "      --append         Append to the -o file instead of truncating\n"
        "      --log-fd FD      Write the report to file descriptor FD\n"
        "  -P, --period MS      PET sampling period in milliseconds (default: 1)\n"
        "  -p, --pid PID        Count an already-running process until it exits\n"
        "  -D, --delay -1       Start disabled; counting starts on \"enable\" from\n"
        "                       --control (only -1 is supported)\n"
        "      --control fifo:CTL[,ACK] | fd:CTL[,ACK]\n"
        "                       perf stat's control channel: \"enable\" starts\n"
        "                       counting, answered with \"ack\" once it has;\n"
        "                       \"disable\" ends it\n"
        "  -i, --no-inherit     Count only the process itself, not its children\n"
        "                       (always so; --inherit is accepted with a warning)\n"
        "  -v, --verbose        Verbose output\n"
        "  -l, --list           List available events\n"
        "  -h, --help           Show this help\n"
        "\n"
        "The counter report goes to stderr (as perf stat does), so the measured\n"
        "program keeps sole ownership of stdout.\n"
        "\n"
        "The command runs as the invoking user (SUDO_UID under sudo, the real\n"
        "uid for a setuid install), and -o/--control paths are opened as that\n"
        "user. A setuid install may only -p the invoking user's processes.\n"
        "\n"
        "This tool uses PET (Profile Every Thread) to accurately measure\n"
        "multi-threaded programs. All threads in the target process are\n"
        "tracked and their counter values aggregated.\n"
        "\n"
        "Hardware events (-l says what each counts and the PMU event it uses):\n",
        prog, prog);
    fprintf(stderr, "  Apple Silicon and Intel:\n");
    print_names(true, true);
    fprintf(stderr, "  Apple Silicon only:\n");
    print_names(true, false);
    fprintf(stderr, "  Intel only:\n");
    print_names(false, true);
    fprintf(stderr,
        "\n"
        "perf's software and tool events, from the kernel trace and the clock:\n"
        "  task-clock, page-faults (or faults)\n"
        "  duration_time, user_time, system_time\n"
        "\n"
        "Example:\n"
        "  sudo %s -e cycles -e instructions -- ./my_benchmark\n"
        "  sudo %s -j -e cycles -e l1d-load-misses -- ./ocaml_program\n"
        "\n",
        prog, prog);
}

// Print the mperf event names and this CPU's raw PMU events, for -l.
static void list_events(void) {
    if (!load_frameworks()) return;

    kpep_db *db = NULL;
    if (kpep_db_create(NULL, &db) != 0) {
        fprintf(stderr, "Failed to load PMC database\n");
        return;
    }

    kpep_db_internal *db_int = (kpep_db_internal *)db;
    const char *arch_name;
#if defined(__arm64__)
    arch_name = "Apple Silicon (arm64)";
#else
    arch_name = "Intel (x86_64)";
#endif
    printf("Architecture:  %s\n", arch_name);
    printf("PMC Database:  %s (%s)\n",
           db_int->name ? db_int->name : "unknown",
           db_int->marketing_name ? db_int->marketing_name : "");
    printf("Fixed counters: %zu, Configurable: %zu\n\n",
           db_int->fixed_counter_count, db_int->config_counter_count);

    printf("mperf event names:\n");
    for (const event_alias_t *a = builtin_aliases; a->name; a++) {
        if (!ARCH_EVENTS(a)[0]) continue;
        const char *used = NULL;
        if (alias_event(db, a, &used))
            printf("  %-18s %s\n  %-18s   %s\n", a->name, used, "", a->meaning);
        else
            printf("  %-18s (not on this CPU)\n  %-18s   %s\n", a->name, "", a->meaning);
    }

    printf("\nNot available on " ARCH_NAME ":\n");
    for (const event_alias_t *a = builtin_aliases; a->name; a++)
        if (!ARCH_EVENTS(a)[0]) printf("  %-18s %s\n", a->name, a->meaning);

    printf("\nAll available events:\n");
    usize count = 0;
    kpep_db_events_count(db, &count);

    kpep_event **events = calloc(count, sizeof(kpep_event *));
    if (events && kpep_db_events(db, events, count * sizeof(kpep_event *)) == 0) {
        for (usize i = 0; i < count; i++) {
            if (events[i] && events[i]->name) {
                printf("  %s", events[i]->name);
                if (events[i]->description) {
                    printf(" - %s", events[i]->description);
                }
                printf("\n");
            }
        }
    }
    free(events);
    kpep_db_free(db);
}

// Unit tests include this file and bring their own main.
#ifdef MPERF_TEST
#define main mperf_main
#endif

int main(int argc, char **argv) {
    // The %' thousands separators in the report are a no-op under the default C
    // locale, so adopt the environment's locale the way perf does.
    setlocale(LC_ALL, "");

    // A harness that closes its end of the ack channel must not kill mperf
    // with SIGPIPE before teardown: the kernel state would stay configured.
    // A failed ack write is reported as a warning instead.
    signal(SIGPIPE, SIG_IGN);

    // Short flags follow perf stat where an equivalent exists. In particular
    // -p is perf's --pid, so the PET sampling period lives on -P/--period.
    enum { OPT_APPEND = 1000, OPT_LOG_FD, OPT_CONTROL, OPT_INHERIT };

    static struct option long_opts[] = {
        {"event",   required_argument, 0, 'e'},
        {"json",    no_argument,       0, 'j'},
        {"output",  required_argument, 0, 'o'},
        {"append",  no_argument,       0, OPT_APPEND},
        {"log-fd",  required_argument, 0, OPT_LOG_FD},
        {"period",  required_argument, 0, 'P'},
        {"pid",     required_argument, 0, 'p'},
        {"delay",   required_argument, 0, 'D'},
        {"control", required_argument, 0, OPT_CONTROL},
        {"inherit", no_argument,       0, OPT_INHERIT},
        {"no-inherit", no_argument,    0, 'i'},
        {"verbose", no_argument,       0, 'v'},
        {"list",    no_argument,       0, 'l'},
        {"help",    no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    const char *events[MAX_LISTED];
    int event_count = 0;
    output_format_t format = OUTPUT_TEXT;
    double sample_period_ms = 1.0;  // 1ms default
    bool verbose = false;
    const char *output_name = NULL;
    int output_fd = -1;
    bool append = false;
    pid_t attach_pid = 0;
    bool delayed = false;
    const char *control_spec = NULL;

    int opt;
    while ((opt = getopt_long(argc, argv, "e:jo:P:p:D:ivlh", long_opts, NULL)) != -1) {
        switch (opt) {
            case 'e':
                if (!add_event_list(optarg, events, &event_count))
                    return 1;
                break;
            case 'j':
                format = OUTPUT_JSON;
                break;
            case 'o':
                output_name = optarg;
                break;
            case OPT_APPEND:
                append = true;
                break;
            case OPT_LOG_FD: {
                unsigned long fd;
                if (!parse_id(optarg, &fd) || fd > INT_MAX) {
                    fprintf(stderr, "Invalid --log-fd: %s\n", optarg);
                    return 1;
                }
                output_fd = (int)fd;
                break;
            }
            case 'P': {
                char *end;
                sample_period_ms = strtod(optarg, &end);
                if (end == optarg || *end || !(sample_period_ms > 0)) {
                    fprintf(stderr, "Invalid sample period\n");
                    return 1;
                }
                break;
            }
            case 'p': {
                unsigned long pid;
                if (!parse_id(optarg, &pid) || pid == 0 || pid > INT32_MAX) {
                    fprintf(stderr, "Invalid pid: %s\n"
                            "  (the PET sampling period is -P/--period MS)\n", optarg);
                    return 1;
                }
                attach_pid = (pid_t)pid;
                break;
            }
            case 'D':
                // perf also takes a positive delay in ms, we currently only support -1
                if (strcmp(optarg, "-1") != 0) {
                    fprintf(stderr, "Error: only --delay -1 is supported\n");
                    return 1;
                }
                delayed = true;
                break;
            case OPT_CONTROL:
                control_spec = optarg;
                break;
            // perf counts child processes by default, and harnesses pass
            // --inherit to be sure. kperf's PID filter sees only the process
            // itself, so accept the flag rather than fail, and say so.
            case OPT_INHERIT:
                fprintf(stderr, "Warning: --inherit: mperf counts only the process "
                                "itself, not the children it forks\n");
                break;
            case 'i':
                break;  // what mperf always does
            case 'v':
                verbose = true;
                break;
            case 'l':
                list_events();
                return 0;
            case 'h':
            default:
                usage(argv[0]);
                return opt == 'h' ? 0 : 1;
        }
    }

    if (attach_pid > 0 && optind < argc) {
        fprintf(stderr, "Error: give either -p PID or a command, not both\n");
        return 1;
    }
    if (attach_pid == 0 && optind >= argc) {
        fprintf(stderr, "Error: No command specified\n");
        usage(argv[0]);
        return 1;
    }

    if (output_name && output_fd >= 0) {
        fprintf(stderr, "Error: cannot use both --output and --log-fd\n");
        return 1;
    }

    if (delayed != (control_spec != NULL)) {
        fprintf(stderr, "Error: --delay -1 must go with --control\n");
        return 1;
    }

    // Before anything is opened by name: who those paths belong to.
    if (!invoker_init()) return 1;

    control_t control = { .ctl_fd = -1, .ack_fd = -1 };
    if (control_spec && !parse_control(control_spec, &control)) return 1;

    // JSON numbers must use C formatting whatever the environment's locale is:
    // a comma decimal separator would emit "ipc": 1,364128 and break parsers.
    if (format == OUTPUT_JSON)
        setlocale(LC_NUMERIC, "C");

    // The report goes to stderr like perf stat, leaving stdout to the measured
    // program. Resolve any redirection now so a bad path fails before we run it.
    FILE *out = stderr;
    if (output_name) {
        int fd = open_as_invoker(output_name,
                                 O_WRONLY | O_CREAT | O_CLOEXEC | (append ? O_APPEND : O_TRUNC),
                                 0666);
        out = fd >= 0 ? fdopen(fd, append ? "a" : "w") : NULL;
        if (!out) {
            int err = errno;
            if (fd >= 0) close(fd);
            errno = err;
            fprintf(stderr, "Error: cannot open %s: %s\n",
                    output_name, strerror(errno));
            return 1;
        }
    } else if (output_fd >= 0) {
        out = fdopen(output_fd, "w");
        if (!out) {
            fprintf(stderr, "Error: cannot use fd %d: %s\n",
                    output_fd, strerror(errno));
            return 1;
        }
    }

    // Default events
    if (event_count == 0) {
        events[event_count++] = "cycles";
        events[event_count++] = "instructions";
    }

    if (!load_frameworks()) return 1;

    pmc_state_t state;
    if (!pmc_init(&state)) return 1;

    for (int i = 0; i < event_count; i++) {
        if (!pmc_add_event(&state, events[i])) {
            pmc_cleanup(&state);
            return 1;
        }
    }
    // PET only reports threads it has counters for, and those threads are
    // what task-clock and page-faults are summed over.
    if (state.pmc_count == 0 && !pmc_add_counter(&state, "cycles", false)) {
        pmc_cleanup(&state);
        return 1;
    }

    // A killed mperf leaves sampling and tracing on, and kperf cannot be
    // reconfigured while it is. perf has no such problem: the kernel drops its
    // events. Reset before anything is configured.
    profiling_cleanup();

    if (!pmc_configure(&state)) {
        pmc_cleanup(&state);
        return 1;
    }

    if (verbose) {
        kpep_db_internal *db_int = (kpep_db_internal *)state.db;
        fprintf(stderr, "PMC database: %s\n", db_int->name);
        fprintf(stderr, "Counter count: %u\n", state.counter_count);
        fprintf(stderr, "Sample period: %.1f ms\n", sample_period_ms);
        fprintf(stderr, "Events: ");
        for (int i = 0; i < state.event_count; i++) {
            fprintf(stderr, "%s%s", state.events[i].name,
                    i < state.event_count - 1 ? ", " : "\n");
        }
    }

    double sample_period_sec = sample_period_ms / 1000.0;
    child_outcome_t outcome = { false, false, 0 };
    char pid_label[32];
    char *attach_argv[] = { pid_label, NULL };
    char **cmd_argv = &argv[optind];
    if (attach_pid > 0) {
        snprintf(pid_label, sizeof(pid_label), "pid %d", attach_pid);
        cmd_argv = attach_argv;
        state.attached_pid = attach_pid;

        // Watch for the exit before the ownership check, so a pid that is
        // recycled after the check is not the one we end up counting. Exec is
        // watched too: the check is repeated whenever the target execs, since
        // it may have become a setuid program.
        int kq = kqueue();
        struct kevent ev;
        EV_SET(&ev, attach_pid, EVFILT_PROC, EV_ADD | EV_CLEAR, NOTE_EXIT | NOTE_EXEC, 0, NULL);
        if (kq < 0 || kevent(kq, &ev, 1, NULL, 0, NULL) < 0) {
            fprintf(stderr, "Error: cannot watch pid %d: %s\n", attach_pid, strerror(errno));
            pmc_cleanup(&state);
            return 1;
        }
        if (!may_attach(attach_pid)) {
            pmc_cleanup(&state);
            return 1;
        }

        g_interrupted = 0;
        struct sigaction old_sa[2];
        install_stop_handlers(old_sa);
        run_with_pet(&state, attach_pid, sample_period_sec, verbose, -1, kq,
                     &control, &outcome);
        restore_stop_handlers(old_sa);
        close(kq);

        if (g_interrupted) outcome.reaped = true;
    } else {
        run_command_pet(&state, cmd_argv, sample_period_sec, verbose, &control,
                        &outcome);
    }

    // Exit with the command's own status, as perf stat does: its exit code when
    // it exited normally, 128 + signal when it was killed. A tool failure that
    // stopped us reaching the command at all reports 1.
    int exit_code = 1;
    if (outcome.reaped) {
        if (WIFSIGNALED(outcome.status)) {
            psignal(WTERMSIG(outcome.status), cmd_argv[0]);
            exit_code = 128 + WTERMSIG(outcome.status);
        } else {
            exit_code = WEXITSTATUS(outcome.status);
        }
    }

    // Like perf, a run that never counted leaves no report, only the error.
    if (!outcome.counted) {
        exit_code = 1;
    } else if (format == OUTPUT_JSON) {
        output_json(&state, out);
    } else {
        output_text(&state, cmd_argv, out);
    }
    fflush(out);
    if (out != stderr) fclose(out);

    pmc_cleanup(&state);
    return exit_code;
}
