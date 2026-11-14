#include "ipc.h"
#include "probe.h"
#include "selftest.h"
#include "runtime.h"

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(FILE *stream)
{
    fprintf(stream,
            "Usage:\n"
            "  ipc-c probe [--json]\n"
            "  ipc-c selftest pattern [--seed S] [--seq N] [--max-payload P] [--varlen]\n"
            "  ipc-c selftest corrupt [--seed S] [--iters N]\n"
            "  ipc-c run --out-dir DIR (--messages N | --duration-s F) [options]\n"
            "    --capacity N --max-payload N --notify poll|always|cond --spin N|auto\n"
            "    --api copy|lease --batch N --profile correctness|perf --varlen --latency\n"
            "    --warmup-s F --seed N --wait-slice-ms N --op-timeout-ms N --watchdog-s F\n"
            "    --rate N --burst N --burst-gap-us N\n"
            "    --producer-delay-us N --producer-delay-every N\n"
            "    --consumer-delay-us N --consumer-delay-every N\n"
            "    --cpu-producer N --cpu-consumer N --producer-exe PATH --consumer-exe PATH\n"
            "    --sessions N --initial-position N --initial-epoch N\n"
            "    --crash-at ROLE:POINT:N --crash-at-syscall ROLE:N --chaos N --hook NAME=VALUE\n"
            "  ipc-c worker ... (controller only; control fd 3, memfd 4)\n");
}

static bool parse_u64(const char *text, uint64_t *out)
{
    char *end = NULL;
    unsigned long long value;
    if (text == NULL || text[0] < '0' || text[0] > '9') {
        return false;
    }
    errno = 0;
    value = strtoull(text, &end, 0);
    if (errno != 0 || end == text || *end != '\0' || value > UINT64_MAX) {
        return false;
    }
    *out = (uint64_t)value;
    return true;
}

int main(int argc, char **argv)
{
    uint64_t seed = 1;
    uint64_t sequence = 0;
    uint64_t maximum = 64;
    uint64_t iterations = 2000;
    bool varlen = false;
    bool is_pattern;

    if (argc >= 2 && (strcmp(argv[1], "run") == 0 || strcmp(argv[1], "worker") == 0)) {
        return ipc_runtime_cli(argc, argv, strcmp(argv[1], "worker") == 0);
    }

    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        usage(stdout);
        return 0;
    }
    if (argc == 4 && strcmp(argv[1], "probe-child") == 0) {
        uint64_t fd = 0;
        uint64_t channel = 0;
        if (!parse_u64(argv[2], &fd) || !parse_u64(argv[3], &channel)
            || fd > (uint64_t)INT_MAX || channel > (uint64_t)INT_MAX) {
            fprintf(stderr, "ERROR: invalid probe descriptors\n");
            return 1;
        }
        return ipc_probe_child((int)fd, (int)channel);
    }
    if (argc >= 2 && strcmp(argv[1], "probe") == 0) {
        if (argc == 2) {
            return ipc_probe(false);
        }
        if (argc == 3 && strcmp(argv[2], "--json") == 0) {
            return ipc_probe(true);
        }
        goto invalid;
    }
    if (argc < 3 || strcmp(argv[1], "selftest") != 0
        || (strcmp(argv[2], "pattern") != 0 && strcmp(argv[2], "corrupt") != 0)) {
        goto invalid;
    }
    is_pattern = strcmp(argv[2], "pattern") == 0;
    for (int i = 3; i < argc; ++i) {
        const char *option = argv[i];
        uint64_t value = 0;
        if (is_pattern && strcmp(option, "--varlen") == 0) {
            varlen = true;
            continue;
        }
        if (i + 1 >= argc || !parse_u64(argv[++i], &value)) {
            goto invalid;
        }
        if (strcmp(option, "--seed") == 0) {
            seed = value;
        } else if (is_pattern && strcmp(option, "--seq") == 0) {
            sequence = value;
        } else if (is_pattern && strcmp(option, "--max-payload") == 0) {
            maximum = value;
        } else if (!is_pattern && strcmp(option, "--iters") == 0) {
            iterations = value;
        } else {
            goto invalid;
        }
    }
    if (is_pattern) {
        if (maximum < IPC_PAYLOAD_MIN || maximum > IPC_PAYLOAD_MAX) {
            goto invalid;
        }
        return ipc_selftest_pattern(seed, sequence, (uint32_t)maximum, varlen);
    }
    if (iterations == 0) {
        goto invalid;
    }
    return ipc_selftest_corrupt(seed, iterations);

invalid:
    fprintf(stderr, "ERROR: invalid arguments\n");
    usage(stderr);
    return 1;
}
