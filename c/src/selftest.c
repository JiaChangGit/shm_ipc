#include "selftest.h"
#include "ipc.h"
#include "internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t mix(uint64_t value)
{
    uint64_t z = value + UINT64_C(0x9e3779b97f4a7c15);
    z = (z ^ (z >> 30U)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27U)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31U);
}

void ipc_put_le64(uint8_t *target, uint64_t value)
{
    for (uint32_t i = 0; i < 8U; ++i) {
        target[i] = (uint8_t)(value >> (8U * i));
    }
}

uint32_t ipc_pattern_length(uint64_t seed, uint64_t seq, uint32_t maximum, bool varlen)
{
    const uint64_t base = mix(seed ^ mix(seq));
    return varlen
        ? 16U + (uint32_t)(mix(base ^ UINT64_C(0x5851f42d4c957f2d)) % (maximum - 15U))
        : maximum;
}

uint32_t ipc_pattern_fill(uint8_t *buffer, uint64_t seed, uint64_t seq,
                        uint32_t maximum, bool varlen)
{
    const uint64_t base = mix(seed ^ mix(seq));
    const uint32_t length = ipc_pattern_length(seed, seq, maximum, varlen);
    ipc_put_le64(buffer, seq);
    ipc_put_le64(buffer + 8U, 0);
    for (uint32_t offset = 16U; offset < length; offset += 8U) {
        uint8_t word[8];
        ipc_put_le64(word, mix(base + (uint64_t)((offset - 16U) / 8U)));
        const uint32_t remaining = length - offset;
        const uint32_t copied = remaining < 8U ? remaining : 8U;
        memcpy(buffer + offset, word, copied);
    }
    return length;
}

static uint64_t fnv1a(const uint8_t *data, uint32_t length)
{
    uint64_t value = UINT64_C(0xcbf29ce484222325);
    for (uint32_t i = 0; i < length; ++i) {
        value = (value ^ data[i]) * UINT64_C(0x100000001b3);
    }
    return value;
}

int ipc_selftest_pattern(uint64_t seed, uint64_t seq, uint32_t maximum, bool varlen)
{
    uint8_t data[IPC_PAYLOAD_MAX];
    if (maximum < IPC_PAYLOAD_MIN || maximum > IPC_PAYLOAD_MAX) {
        fprintf(stderr, "FAIL pattern: max_payload is outside [64, 4096]\n");
        return 1;
    }
    const uint32_t length = ipc_pattern_fill(data, seed, seq, maximum, varlen);
    printf("len=%" PRIu32 " fnv=%016" PRIx64 "\n", length, fnv1a(data, length));
    return 0;
}

uint32_t ipc_histogram_index(uint64_t value)
{
    if (value < 8U) {
        return (uint32_t)value;
    }
    uint32_t exponent = 0;
    for (uint64_t remaining = value; remaining > 1U; remaining >>= 1U) {
        ++exponent;
    }
    return (exponent - 3U) * 8U + 8U
        + (uint32_t)((value >> (exponent - 3U)) & UINT64_C(7));
}

static uint64_t histogram_low(uint32_t index)
{
    if (index < 8U) {
        return index;
    }
    const uint32_t exponent = (index - 8U) / 8U + 3U;
    return (uint64_t)(8U + (index - 8U) % 8U) << (exponent - 3U);
}

int ipc_selftest_vectors(void)
{
    static const struct {
        uint64_t seed;
        uint64_t seq;
        uint32_t maximum;
        bool varlen;
        uint32_t length;
        uint64_t hash;
    } golden[] = {
        {1, 0, 64, false, 64, UINT64_C(0x183dda66b882c1ec)},
        {1, 1, 256, true, 147, UINT64_C(0xd1955f24e0c6e02b)},
        {42, UINT64_C(4294967295), 4096, true, 231, UINT64_C(0xc7045a8bfc0dbc63)},
        {UINT64_C(3735928559), UINT64_C(123456789), 4096, false, 4096,
         UINT64_C(0x9610133b26af54fa)},
        {7, 65536, 64, true, 24, UINT64_C(0x370af37d4d8e73bb)}
    };
    uint8_t data[IPC_PAYLOAD_MAX];
    for (size_t i = 0; i < sizeof(golden) / sizeof(golden[0]); ++i) {
        const uint32_t length = ipc_pattern_fill(data, golden[i].seed, golden[i].seq,
                                        golden[i].maximum, golden[i].varlen);
        if (length != golden[i].length || fnv1a(data, length) != golden[i].hash) {
            fprintf(stderr, "FAIL golden vector %zu\n", i);
            return 1;
        }
    }
    for (uint32_t i = 0; i < 496U; ++i) {
        const uint64_t low = histogram_low(i);
        const uint64_t high = i == 495U ? UINT64_MAX : histogram_low(i + 1U) - 1U;
        if (ipc_histogram_index(low) != i || ipc_histogram_index(high) != i) {
            fprintf(stderr, "FAIL histogram boundary %" PRIu32 "\n", i);
            return 1;
        }
    }
    if (ipc_histogram_index(8) != 8U || ipc_histogram_index(15) != 15U
        || ipc_histogram_index(16) != 16U || ipc_histogram_index(1000) != 63U
        || histogram_low(63) != 960U || ipc_histogram_index(UINT64_MAX) != 495U) {
        fprintf(stderr, "FAIL histogram reference values\n");
        return 1;
    }
    printf("PASS golden_vectors=5 histogram_buckets=496\n");
    return 0;
}

static bool legal_status(int status)
{
    return status >= IPC_OK && status <= IPC_PEER_LOST;
}

int ipc_selftest_spin(void)
{
    /* 由已驗證的 Python --spin-vectors 取得，避免用同一個 C 公式算預期值。 */
    static const uint32_t first_after[] = {128, 64, 32, 16};
    static const uint32_t growth_after[] = {8208, 10160, 12624, 15472, 16384, 16384};
    static const uint32_t growth_k[] = {16384, 8000, 10000, 12000, 15000, 16384};
    static const uint32_t decline_after[] = {8192, 4096, 2048, 1024, 512, 256, 128, 64, 32, 16};
    ipc_spin_state spin;
    ipc_spin_init(&spin);
    if (spin.limit != 256U || spin.waits != 0) {
        fprintf(stderr, "FAIL spin initial state\n");
        return 1;
    }
    for (uint32_t i = 0; i < 64U; ++i) {
        const uint32_t before = spin.limit;
        const uint32_t expected_limit = (i + 1U) % 32U == 0 ? 16384U : before;
        const uint32_t limit = ipc_spin_limit(&spin);
        bool satisfied = false;
        uint32_t k = 0;
        uint32_t expected_after = 16;
        if (i < 4U) {
            expected_after = first_after[i];
        } else if (i >= 31U && i <= 36U) {
            satisfied = true;
            k = growth_k[i - 31U];
            expected_after = growth_after[i - 31U];
        } else if (i >= 37U && i <= 46U) {
            expected_after = decline_after[i - 37U];
        } else if (i == 63U) {
            satisfied = true;
        }
        ipc_spin_feedback(&spin, satisfied, k);
        if (limit != expected_limit || spin.waits != (uint64_t)i + 1U || spin.limit != expected_after) {
            fprintf(stderr, "FAIL spin vector wait=%" PRIu32 " limit=%" PRIu32
                    " expected_limit=%" PRIu32 " after=%" PRIu32 " expected_after=%" PRIu32 "\n",
                    i + 1U, limit, expected_limit, spin.limit, expected_after);
            return 1;
        }
    }
    printf("PASS spin_vectors=64 probe_waits=32,64 final_limit=%" PRIu32 "\n", spin.limit);
    return 0;
}

const uint8_t ipc_corrupt_generation[16] = {0x43, 0x4f, 0x52, 0x52, 0x55, 0x50, 0x54};

int ipc_corrupt_image_init(void *image, size_t size)
{
    const ipc_config config = {8, 64, IPC_NOTIFY_POLL, 0, 0};
    uint32_t stride = 0;
    size_t expected = 0;
    if (ipc_layout_size(&config, &stride, &expected) != IPC_OK || size != expected) {
        return IPC_INVALID_ARGUMENT;
    }
    const int status = ipc_region_initialize(image, size, &config, ipc_corrupt_generation);
    if (status != IPC_OK) return status;
    uint8_t *bytes = image;
    /* U13 的合成影像：五筆已發布資料，Producer 私有游標仍由 initial_position 起算。 */
    for (uint64_t position = 0; position < 5U; ++position) {
        uint8_t *slot = bytes + IPC_HEADER_SIZE + (size_t)position * stride;
        const ipc_slot_header header = {position, 8, 0};
        memcpy(slot, &header, sizeof(header));
        ipc_put_le64(slot + sizeof(header), position);
    }
    atomic_store_explicit(&((ipc_header *)image)->tail, 5, memory_order_relaxed);
    return IPC_OK;
}

void ipc_corrupt_mutate(uint8_t *image, size_t size, uint64_t *random_state)
{
    *random_state = mix(*random_state);
    const uint32_t count = 1U + (uint32_t)(*random_state & UINT64_C(7));
    for (uint32_t i = 0; i < count; ++i) {
        *random_state = mix(*random_state);
        const size_t offset = (size_t)(*random_state % (uint64_t)size);
        const uint8_t value = (uint8_t)((*random_state >> 32U) | UINT64_C(1));
        image[offset] ^= value;
    }
}

int ipc_selftest_corrupt(uint64_t seed, uint64_t iters)
{
    const ipc_config config = {8, 64, IPC_NOTIFY_POLL, 0, 0};
    uint8_t *original = NULL;
    uint8_t *image = NULL;
    ipc_endpoint *producer = NULL;
    ipc_endpoint *consumer = NULL;
    uint32_t stride = 0;
    size_t size = 0;
    uint64_t random_state = seed;
    uint64_t rejections = 0;
    uint64_t receives = 0;
    uint64_t sends = 0;
    int result = 1;
    if (ipc_layout_size(&config, &stride, &size) != IPC_OK) {
        goto cleanup;
    }
    original = aligned_alloc(64, size);
    image = aligned_alloc(64, size);
    if (original == NULL || image == NULL
        || ipc_corrupt_image_init(original, size) != IPC_OK) {
        goto cleanup;
    }
    for (uint64_t iteration = 0; iteration < iters; ++iteration) {
        uint8_t guarded[80];
        const uint8_t send_data[64] = {0};
        memset(guarded, 0xa5, sizeof(guarded));
        memcpy(image, original, size);
        const bool before_attach = (iteration & UINT64_C(1)) == 0;
        if (before_attach) {
            ipc_corrupt_mutate(image, size, &random_state);
        }
        const int producer_status = ipc_endpoint_open_mem(image, size, ipc_corrupt_generation,
                                                         IPC_ROLE_PRODUCER, NULL, &producer);
        const int consumer_status = ipc_endpoint_open_mem(image, size, ipc_corrupt_generation,
                                                         IPC_ROLE_CONSUMER, NULL, &consumer);
        if (!legal_status(producer_status) || !legal_status(consumer_status)
            || (producer_status == IPC_OK) != (producer != NULL)
            || (consumer_status == IPC_OK) != (consumer != NULL)) {
            fprintf(stderr, "FAIL corrupt attachment at iteration=%" PRIu64 "\n", iteration);
            goto cleanup;
        }
        rejections += (uint64_t)(producer_status != IPC_OK) + (uint64_t)(consumer_status != IPC_OK);
        atomic_store_explicit(&((ipc_header *)image)->lifecycle_state, IPC_STATE_RUNNING,
                              memory_order_release);
        if (!before_attach) {
            ipc_corrupt_mutate(image, size, &random_state);
        }
        for (uint32_t call = 0; call < 32U; ++call) {
            if (consumer != NULL) {
                uint32_t length = 0;
                const int status = ipc_try_recv(consumer, guarded + 8U, 64, &length);
                ++receives;
                if (!legal_status(status) || length > 64U) {
                    fprintf(stderr, "FAIL corrupt receive at iteration=%" PRIu64 "\n", iteration);
                    goto cleanup;
                }
            }
        }
        for (uint32_t call = 0; call < 32U; ++call) {
            if (producer != NULL) {
                const int status = ipc_try_send(producer, send_data, 64);
                ++sends;
                if (!legal_status(status)) {
                    fprintf(stderr, "FAIL corrupt send at iteration=%" PRIu64 "\n", iteration);
                    goto cleanup;
                }
            }
        }
        for (uint32_t i = 0; i < 8U; ++i) {
            if (guarded[i] != 0xa5U || guarded[72U + i] != 0xa5U) {
                fprintf(stderr, "FAIL corrupt receive buffer canary at iteration=%" PRIu64 "\n", iteration);
                goto cleanup;
            }
        }
        ipc_endpoint_close(consumer);
        ipc_endpoint_close(producer);
        consumer = NULL;
        producer = NULL;
    }
    printf("PASS corrupt seed=%" PRIu64 " iters=%" PRIu64
           " attach_rejections=%" PRIu64 " recv_calls=%" PRIu64 " send_calls=%" PRIu64 "\n",
           seed, iters, rejections, receives, sends);
    result = 0;
cleanup:
    ipc_endpoint_close(consumer);
    ipc_endpoint_close(producer);
    free(image);
    free(original);
    return result;
}
