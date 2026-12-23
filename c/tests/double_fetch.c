/* 對方在你檢查的同時改寫記憶體。說明在 docs/learning/double-fetch.md。
 *
 * 一個程序不停把共享的 capacity 和 max_payload 輪流換成 2^30 再換回來，另一個程序不停接上。
 * 三種接上的寫法只差在怎麼讀這兩個欄位；接上成功卻存下 2^30，就是用了沒檢查過的數字。
 */
#include "internal.h"

#include <inttypes.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int ipc_layout_validate(const void *base, size_t size, const uint8_t generation[16],
                        struct ipc_region *out);

enum { GOOD_CAPACITY = 8, GOOD_PAYLOAD = 64, BAD_VALUE = 1 << 30, SENDS = 64, SKIPPED = 77 };

typedef int (*attach_function)(const void *, size_t, const uint8_t[16], struct ipc_region *);

typedef struct tally {
    uint64_t attempts;
    uint64_t accepted;
    uint64_t capacity; /* 存下沒檢查過的 capacity 幾次 */
    uint64_t payload;  /* 存下沒檢查過的 max_payload 幾次 */
} tally;

static const ipc_config config = {GOOD_CAPACITY, GOOD_PAYLOAD, IPC_NOTIFY_POLL, 0, 0};
static const uint8_t generation[16] = {0x44, 0x4f, 0x55, 0x42, 0x4c, 0x45};

static int layout_size(const ipc_config *cfg, uint32_t *stride, size_t *size)
{
    if (cfg->capacity < IPC_CAPACITY_MIN || cfg->capacity > IPC_CAPACITY_MAX ||
        (cfg->capacity & (cfg->capacity - 1U)) != 0U ||
        cfg->max_payload < IPC_PAYLOAD_MIN || cfg->max_payload > IPC_PAYLOAD_MAX ||
        cfg->notify_mode > IPC_NOTIFY_COND || cfg->flags != 0U) {
        return IPC_INVALID_ARGUMENT;
    }
    *stride = (IPC_SLOT_HEADER_BYTES + cfg->max_payload + 63U) & ~UINT32_C(63);
    *size = (size_t)IPC_HEADER_SIZE + (size_t)cfg->capacity * *stride;
    return IPC_OK;
}

/* 寫法一：原始碼就讀了兩次，檢查一次、存下一次。volatile 讓編譯器照做。 */
static __attribute__((noinline)) int attach_twice(const void *base, size_t size,
                                                  const uint8_t expected[16],
                                                  struct ipc_region *out)
{
    const volatile ipc_header *header = base;
    ipc_config cfg = config;
    uint32_t stride = 0;
    size_t needed = 0;

    (void)expected;
    cfg.capacity = header->capacity;
    cfg.max_payload = header->max_payload;
    if (layout_size(&cfg, &stride, &needed) != IPC_OK || needed != size) {
        return IPC_ABI_MISMATCH;
    }
    memset(out, 0, sizeof(*out));
    out->config = cfg;
    out->config.capacity = header->capacity;
    out->config.max_payload = header->max_payload;
    out->slot_stride = stride;
    return IPC_OK;
}

/* 寫法二：D012 修正之前的 c/src/layout.c，原樣保留。原始碼只讀一次，但沒有 volatile，
 * 所以真正讀幾次由編譯器決定；換編譯器或最佳化等級，結果就可能不同。 */
static __attribute__((noinline)) int attach_plain(const void *base, size_t size,
                                                  const uint8_t expected[16],
                                                  struct ipc_region *out)
{
    const ipc_header *header = base;
    uint8_t magic[8];
    uint8_t observed_generation[16];
    uint32_t abi_version;
    uint32_t header_size;
    uint32_t observed_stride;
    uint32_t reserved;
    uint64_t observed_total;
    uint32_t expected_stride = 0;
    size_t expected_size = 0;
    ipc_config cfg;

    memcpy(magic, header->magic, sizeof(magic));
    abi_version = header->abi_version;
    header_size = header->header_size;
    memcpy(observed_generation, header->generation, sizeof(observed_generation));
    cfg.capacity = header->capacity;
    cfg.max_payload = header->max_payload;
    observed_stride = header->slot_stride;
    cfg.flags = header->flags;
    observed_total = header->total_bytes;
    cfg.notify_mode = header->notify_mode;
    reserved = header->reserved;
    cfg.initial_position = header->initial_position;
    if (memcmp(magic, "SIPC0001", sizeof(magic)) != 0 || abi_version != IPC_ABI_VERSION ||
        header_size != IPC_HEADER_SIZE || memcmp(observed_generation, expected, 16) != 0 ||
        layout_size(&cfg, &expected_stride, &expected_size) != IPC_OK ||
        observed_stride != expected_stride || observed_total != (uint64_t)expected_size ||
        expected_size != size || reserved != 0U) {
        return IPC_ABI_MISMATCH;
    }
    if (atomic_load_explicit(&header->lifecycle_state, memory_order_acquire) != IPC_STATE_READY) {
        return IPC_INVALID_STATE;
    }
    memset(out, 0, sizeof(*out));
    out->config = cfg;
    out->slot_stride = expected_stride;
    memcpy(out->generation, observed_generation, sizeof(out->generation));
    return IPC_OK;
}

static uint64_t now_ns(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        perror("clock_gettime");
        exit(1);
    }
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static tally race(attach_function attach, const void *memory, size_t size, uint64_t duration_ns)
{
    const uint64_t deadline = now_ns() + duration_ns;
    tally result = {0, 0, 0, 0};

    do {
        for (uint32_t i = 0; i < 4096U; ++i) {
            struct ipc_region region;

            result.attempts += 1U;
            if (attach(memory, size, generation, &region) == IPC_OK) {
                result.accepted += 1U;
                result.capacity += (uint64_t)(region.config.capacity != GOOD_CAPACITY);
                result.payload += (uint64_t)(region.config.max_payload != GOOD_PAYLOAD);
            }
        }
    } while (now_ns() < deadline);
    return result;
}

/* 真的拿沒檢查過的容量來用：送出 64 筆，看寫到哪裡才停。 */
static int use_unchecked(void *memory, size_t size, _Atomic uint32_t *sent, int *signal_number)
{
    int status = 0;
    const pid_t child = fork();

    if (child < 0) {
        perror("fork");
        return -1;
    }
    if (child == 0) {
        const struct rlimit no_core = {0, 0};
        const uint8_t message[64] = {0x5a};
        ipc_endpoint *producer = NULL;

        (void)signal(SIGSEGV, SIG_DFL);
        (void)setrlimit(RLIMIT_CORE, &no_core);
        if (ipc_region_initialize(memory, size, &config, generation) != IPC_OK ||
            ipc_endpoint_open_mem(memory, size, generation, IPC_ROLE_PRODUCER, NULL,
                                  &producer) != IPC_OK) {
            _exit(2);
        }
        producer->region.config.capacity = BAD_VALUE;
        atomic_store_explicit(producer->state, IPC_STATE_RUNNING, memory_order_release);
        for (uint32_t i = 0; i < SENDS; ++i) {
            if (ipc_try_send(producer, message, sizeof(message)) != IPC_OK) {
                _exit(3);
            }
            atomic_fetch_add_explicit(sent, 1U, memory_order_relaxed);
        }
        _exit(0);
    }
    if (waitpid(child, &status, 0) != child) {
        perror("waitpid");
        return -1;
    }
    *signal_number = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    return 0;
}

static void report(const char *name, tally result)
{
    printf("%-16s attempts=%" PRIu64 " accepted=%" PRIu64 " unchecked: capacity=%" PRIu64
           " max_payload=%" PRIu64 "\n",
           name, result.attempts, result.accepted, result.capacity, result.payload);
    (void)fflush(stdout);
}

int main(int argc, char **argv)
{
    const long page = sysconf(_SC_PAGESIZE);
    const long seconds = argc > 1 ? strtol(argv[1], NULL, 10) : 2;
    uint32_t stride = 0;
    size_t size = 0;
    size_t usable;
    uint8_t *memory;
    _Atomic uint32_t *sent;
    pid_t peer;
    cpu_set_t cpus;
    int signal_number = 0;

    if (argc > 2 || seconds < 1 || seconds > 60 || page <= 0) {
        fprintf(stderr, "Usage: ipc-double-fetch [seconds per version, 1-60]\n");
        return 2;
    }
    CPU_ZERO(&cpus);
    if (sched_getaffinity(0, sizeof(cpus), &cpus) != 0 || CPU_COUNT(&cpus) < 2) {
        printf("SKIPPED two processors are needed to read and write at the same time\n");
        return SKIPPED;
    }
    if (ipc_layout_size(&config, &stride, &size) != IPC_OK) {
        return 1;
    }
    /* 映射之後放一頁不能碰的記憶體，寫出去才會立刻看得到。 */
    usable = (size + (size_t)page - 1U) / (size_t)page * (size_t)page;
    memory = mmap(NULL, usable + (size_t)page, PROT_READ | PROT_WRITE,
                  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    sent = mmap(NULL, (size_t)page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED || sent == MAP_FAILED ||
        mprotect(memory + usable, (size_t)page, PROT_NONE) != 0 ||
        ipc_region_initialize(memory, size, &config, generation) != IPC_OK) {
        perror("setup");
        return 1;
    }

    peer = fork();
    if (peer < 0) {
        perror("fork");
        return 1;
    }
    if (peer == 0) {
        volatile ipc_header *header = (volatile ipc_header *)memory;

        (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
        for (;;) {
            header->capacity = BAD_VALUE;
            header->capacity = GOOD_CAPACITY;
            header->max_payload = BAD_VALUE;
            header->max_payload = GOOD_PAYLOAD;
        }
    }

    printf("peer keeps switching capacity (%d) and max_payload (%d) to %d and back\n",
           GOOD_CAPACITY, GOOD_PAYLOAD, BAD_VALUE);
    const uint64_t duration = (uint64_t)seconds * UINT64_C(1000000000);
    const tally twice = race(attach_twice, memory, size, duration);
    report("source-twice", twice);
    const tally plain = race(attach_plain, memory, size, duration);
    report("compiler-decides", plain);
    const tally once = race(ipc_layout_validate, memory, size, duration);
    report("project", once);
    (void)kill(peer, SIGKILL);
    (void)waitpid(peer, NULL, 0);

    if (use_unchecked(memory, size, sent, &signal_number) != 0) {
        return 1;
    }
    printf("using unchecked=%d: slots=%d sent=%" PRIu32 " signal=%d\n", BAD_VALUE,
           GOOD_CAPACITY, atomic_load_explicit(sent, memory_order_relaxed), signal_number);

    /* 第一種寫法是對照：有一個欄位連它都抓不到，這次實驗就沒有說明那個欄位。
     * 第二種只列出數字，因為讀幾次由編譯器決定。 */
    if (once.capacity != 0U || once.payload != 0U || signal_number != SIGSEGV ||
        once.accepted == 0U) {
        printf("FAIL\n");
        return 1;
    }
    if (twice.capacity == 0U || twice.payload == 0U) {
        printf("SKIPPED the control did not catch a change of both fields; nothing was shown\n");
        return SKIPPED;
    }
    printf("PASS the project stored only checked values\n");
    return 0;
}
