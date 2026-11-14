#include "runtime.h"
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool number(const char *text, uint64_t *out)
{
    char *end;
    if (text[0] < '0' || text[0] > '9') return false;
    errno = 0;
    unsigned long long v = strtoull(text, &end, 0);
    if (errno || end == text || *end || v > UINT64_MAX) return false;
    *out = (uint64_t)v;
    return true;
}

static bool seconds(const char *text, uint64_t *out)
{
    char *end;
    if (text[0] < '0' || text[0] > '9') return false;
    errno = 0;
    double v = strtod(text, &end);
    if (errno || end == text || *end || !isfinite(v) || v < 0
        || v >= (double)INT64_MAX / 1e9) return false;
    *out = (uint64_t)(v * 1e9);
    return true;
}

static bool role_name(const char *text, ipc_runtime_role *role)
{
    if (strcmp(text, "controller") == 0) *role = IPC_RUN_CONTROLLER;
    else if (strcmp(text, "producer") == 0) *role = IPC_RUN_PRODUCER;
    else if (strcmp(text, "consumer") == 0) *role = IPC_RUN_CONSUMER;
    else return false;
    return true;
}

static bool crash_spec(ipc_run_options *o, const char *text, bool syscall_mode)
{
    char buffer[128];
    if (strlen(text) >= sizeof(buffer)) return false;
    strcpy(buffer, text);
    char *point = strchr(buffer, ':');
    if (point == NULL) return false;
    *point++ = 0;
    ipc_runtime_role role;
    if (!role_name(buffer, &role)) return false;
    uint64_t n;
    if (syscall_mode) {
        if (!number(point, &n) || n == 0) return false;
        o->syscall_crash_enabled = true;
        o->syscall_crash_role = role;
        o->syscall_crash_n = n;
        return true;
    }
    char *count = strchr(point, ':');
    if (count == NULL) return false;
    *count++ = 0;
    if (!number(count, &n) || (role != IPC_RUN_CONTROLLER && n == 0)
        || (role == IPC_RUN_CONTROLLER && n > INT64_MAX / UINT64_C(1000000))) return false;
    static const char *const producer[] = {"BEFORE_SLOT_WRITE", "BEFORE_TAIL_PUBLISH",
        "AFTER_TAIL_PUBLISH", "AFTER_WAKE", "BEFORE_WAIT"};
    static const char *const consumer[] = {"BEFORE_SLOT_READ", "BEFORE_HEAD_RELEASE",
        "AFTER_HEAD_RELEASE", "AFTER_WAKE", "BEFORE_WAIT"};
    static const char *const controller[] = {"AFTER_CREATE", "AFTER_SPAWN",
        "AFTER_ATTACHED", "RUNNING", "DRAINING"};
    const char *const *points = role == IPC_RUN_CONTROLLER ? controller
                            : role == IPC_RUN_PRODUCER ? producer : consumer;
    bool found = false;
    for (unsigned i = 0; i < 5; ++i) if (strcmp(point, points[i]) == 0) found = true;
    if (!found) return false;
    o->crash_enabled = true; o->crash_role = role; o->crash_n = n;
    strcpy(o->crash_point, point);
    return true;
}

static bool hook(ipc_run_options *o, const char *text)
{
    const char *equal = strchr(text, '=');
    uint64_t value;
    if (equal == NULL || !number(equal+1, &value)) return false;
    size_t n = (size_t)(equal-text);
#define HOOK(name, field, type, max) \
    if (n == strlen(name) && strncmp(text, name, n) == 0) { \
        if (value > (max)) { return false; } \
        o->field = (type)value; return true; }
    HOOK("producer_pre_wait_sleep_ms", producer_pre_wait_ms, uint32_t, UINT32_MAX)
    HOOK("consumer_pre_wait_sleep_ms", consumer_pre_wait_ms, uint32_t, UINT32_MAX)
    HOOK("producer_start_delay_ms", producer_start_delay_ms, uint64_t, INT64_MAX/UINT64_C(1000000))
    HOOK("consumer_start_delay_ms", consumer_start_delay_ms, uint64_t, INT64_MAX/UINT64_C(1000000))
#undef HOOK
    return false;
}

int ipc_runtime_cli(int argc, char **argv, bool worker)
{
    ipc_run_options o = {
        .config = {.capacity=1024, .max_payload=256, .notify_mode=IPC_NOTIFY_ALWAYS},
        .wait = {.wait_slice_ms=50, .control_fd=-1},
        .producer_exe="/proc/self/exe", .consumer_exe="/proc/self/exe",
        .seed=1, .batch=1, .sessions=1, .op_timeout_ns=UINT64_C(10000000000),
        .producer_delay_every=1, .consumer_delay_every=1,
        .cpu_producer=-1, .cpu_consumer=-1, .original_argc=argc, .original_argv=argv
    };
    bool messages=false, duration=false, warmup=false;
    unsigned worker_fields=0;
    for (int i=2; i<argc; ++i) {
        const char *key=argv[i];
        if (strcmp(key,"--varlen")==0) { o.varlen=true; continue; }
        if (strcmp(key,"--latency")==0) { o.latency=true; continue; }
        if (++i >= argc) goto invalid;
        const char *value=argv[i];
        uint64_t v=0;
        if (strcmp(key,"--out-dir")==0) { o.out_dir=value; continue; }
        if (strcmp(key,"--producer-exe")==0) { o.producer_exe=value; continue; }
        if (strcmp(key,"--consumer-exe")==0) { o.consumer_exe=value; continue; }
        if (strcmp(key,"--notify")==0) {
            if (strcmp(value,"poll")==0) o.config.notify_mode=IPC_NOTIFY_POLL;
            else if (strcmp(value,"always")==0) o.config.notify_mode=IPC_NOTIFY_ALWAYS;
            else if (strcmp(value,"cond")==0) o.config.notify_mode=IPC_NOTIFY_COND;
            else goto invalid;
            continue;
        }
        if (strcmp(key,"--api")==0) {
            if (strcmp(value,"copy")==0) o.lease=false;
            else if (strcmp(value,"lease")==0) o.lease=true;
            else goto invalid;
            continue;
        }
        if (strcmp(key,"--profile")==0) {
            if (strcmp(value,"correctness")==0) o.perf=false;
            else if (strcmp(value,"perf")==0) o.perf=true;
            else goto invalid;
            continue;
        }
        if (strcmp(key,"--spin")==0) {
            o.wait.spin_auto=strcmp(value,"auto")==0;
            if (!o.wait.spin_auto) {
                if (!number(value,&v) || v>UINT32_MAX) goto invalid;
                o.wait.spin_limit=(uint32_t)v;
            }
            continue;
        }
        if (strcmp(key,"--crash-at")==0 || strcmp(key,"--crash-at-syscall")==0) {
            if (!crash_spec(&o,value,strcmp(key,"--crash-at-syscall")==0)) goto invalid;
            continue;
        }
        if (strcmp(key,"--hook")==0) { if (!hook(&o,value)) goto invalid; continue; }
        if (strcmp(key,"--duration-s")==0) {
            if (duration || !seconds(value,&o.duration_ns) || !o.duration_ns) goto invalid;
            duration=true; o.duration_mode=true; continue;
        }
        if (strcmp(key,"--warmup-s")==0) {
            if (!seconds(value,&o.warmup_ns)) goto invalid;
            warmup=true; continue;
        }
        if (strcmp(key,"--watchdog-s")==0) {
            if (!seconds(value,&o.watchdog_ns)) goto invalid;
            continue;
        }
        if (worker && strcmp(key,"--role")==0) {
            if ((worker_fields&1U) || !role_name(value,&o.role) || o.role==IPC_RUN_CONTROLLER) goto invalid;
            worker_fields|=1U; continue;
        }
        if (worker && strcmp(key,"--generation")==0) {
            if ((worker_fields&2U) || strlen(value)!=32) goto invalid;
            for (unsigned k=0; k<16; ++k) {
                unsigned byte=0;
                for (unsigned j=0; j<2; ++j) {
                    char ch=value[2*k+j];
                    unsigned digit;
                    if (ch>='0' && ch<='9') digit=(unsigned)(ch-'0');
                    else if(ch>='a' && ch<='f') digit=(unsigned)(ch-'a')+10U;
                    else if(ch>='A' && ch<='F') digit=(unsigned)(ch-'A')+10U;
                    else goto invalid;
                    byte=byte*16U+digit;
                }
                o.generation[k]=(uint8_t)byte;
            }
            worker_fields|=2U; continue;
        }
        if (!number(value,&v)) goto invalid;
#define U32_OPT(name, field, min) \
        if (strcmp(key,name)==0) { if(v<(min) || v>UINT32_MAX) goto invalid; o.field=(uint32_t)v; continue; }
#define U64_OPT(name, field) \
        if (strcmp(key,name)==0) { o.field=v; continue; }
        U32_OPT("--capacity",config.capacity,IPC_CAPACITY_MIN)
        U32_OPT("--max-payload",config.max_payload,IPC_PAYLOAD_MIN)
        U32_OPT("--wait-slice-ms",wait.wait_slice_ms,1)
        U32_OPT("--batch",batch,1)
        U32_OPT("--sessions",sessions,1)
        if (strcmp(key,"--initial-epoch")==0) {
            if(v>UINT32_MAX) goto invalid;
            o.initial_epoch=(uint32_t)v; continue;
        }
        U64_OPT("--initial-position",config.initial_position)
        U64_OPT("--seed",seed)
        U64_OPT("--rate",rate)
        U64_OPT("--burst",burst)
        U64_OPT("--burst-gap-us",burst_gap_us)
        U64_OPT("--producer-delay-us",producer_delay_us)
        U64_OPT("--consumer-delay-us",consumer_delay_us)
        if (strcmp(key,"--producer-delay-every")==0) { if(!v) goto invalid; o.producer_delay_every=v; continue; }
        if (strcmp(key,"--consumer-delay-every")==0) { if(!v) goto invalid; o.consumer_delay_every=v; continue; }
        if (strcmp(key,"--messages")==0) {
            if (messages || !v) goto invalid;
            o.messages=v; messages=true; continue;
        }
        if (strcmp(key,"--op-timeout-ms")==0) {
            if (!v || v>INT64_MAX/UINT64_C(1000000)) goto invalid;
            o.op_timeout_ns=v*UINT64_C(1000000); continue;
        }
        if (strcmp(key,"--cpu-producer")==0 || strcmp(key,"--cpu-consumer")==0) {
            if(v>=CPU_SETSIZE) goto invalid;
            if(strcmp(key,"--cpu-producer")==0) o.cpu_producer=(int)v;
            else o.cpu_consumer=(int)v;
            continue;
        }
        if (strcmp(key,"--chaos")==0) { o.wait.chaos_enabled=true; o.wait.chaos_seed=v; continue; }
        if (worker && strcmp(key,"--parent-pid")==0) {
            if((worker_fields&4U) || !v || v>INT_MAX) goto invalid;
            o.parent_pid=(pid_t)v; worker_fields|=4U; continue;
        }
        if (worker && strcmp(key,"--session-index")==0) {
            if((worker_fields&8U) || v>UINT32_MAX) goto invalid;
            o.session_index=(uint32_t)v; worker_fields|=8U; continue;
        }
        goto invalid;
#undef U32_OPT
#undef U64_OPT
    }
    uint32_t stride;
    size_t size;
    if (!o.out_dir || !*o.out_dir || !*o.producer_exe || !*o.consumer_exe
        || messages==duration || (warmup&&!duration) || (worker&&worker_fields!=15U)
        || ipc_layout_size(&o.config,&stride,&size)!=IPC_OK
        || o.messages>UINT64_MAX-o.config.initial_position
        || o.config.initial_position==UINT64_MAX
        || o.duration_ns>(uint64_t)INT64_MAX-o.warmup_ns
        || o.burst_gap_us>INT64_MAX/1000U || o.producer_delay_us>INT64_MAX/1000U
        || o.consumer_delay_us>INT64_MAX/1000U || (o.burst_gap_us&&!o.burst)) goto invalid;
    if (worker && o.session_index>0) {
        o.crash_enabled=false; o.syscall_crash_enabled=false; o.wait.chaos_enabled=false;
        o.producer_pre_wait_ms=o.consumer_pre_wait_ms=0;
        o.producer_start_delay_ms=o.consumer_start_delay_ms=0;
    }
    return worker ? ipc_worker_run(&o) : ipc_controller_run(&o);
invalid:
    fprintf(stderr,"ERROR: invalid %s arguments\n",worker?"worker":"run");
    return 1;
}
