/* 用真的佇列走一遍「寫好了」和「交出去」的差別。網頁 web/steps.html 第 2 章的每一步都是它印的。
 *
 *   ipc-steps wait   寫好兩筆沒有交，就想等空位
 *   ipc-steps flush  等以前先交出去
 *
 * 每呼叫一次就印一行 JSON：呼叫了什麼、回傳什麼、共用的 head 和 tail、兩邊自己記的數量、每一格的內容。
 */
#include "ipc.h"
#include "internal.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CAPACITY = 2 };

static ipc_header *header;
static ipc_endpoint *producer;
static ipc_endpoint *consumer;
static uint32_t stride;

static int show(char who, const char *call, int status)
{
    printf("{\"who\": \"%c\", \"call\": \"%s\", \"status\": \"%s\", \"head\": %" PRIu64 ", \"tail\": %" PRIu64
           ", \"staged\": %" PRIu32 ", \"deferred\": %" PRIu32 ", \"slots\": [",
           who, call, status == IPC_OK ? "OK" : status == IPC_WOULD_BLOCK ? "WOULD_BLOCK" : "ERROR",
           atomic_load(&header->head), atomic_load(&header->tail), producer->staged, consumer->deferred);
    for (uint32_t i = 0; i < CAPACITY; ++i) {
        const char letter = *((const char *)header + sizeof(*header) + (size_t)i * stride + sizeof(ipc_slot_header));
        printf("%s\"%.1s\"", i == 0 ? "" : ", ", letter == '\0' ? "" : &letter);
    }
    puts("]}");
    return status;
}

static void put(char letter)
{
    uint8_t *payload = NULL;
    const int status = ipc_send_claim(producer, &payload);
    if (status != IPC_OK) {
        show('P', "ipc_send_claim", status);
        return;
    }
    payload[0] = (uint8_t)letter;
    show('P', "ipc_send_stage", ipc_send_stage(producer, 1));
}

static void take(void)
{
    const uint8_t *payload = NULL;
    uint32_t length = 0;
    const int status = ipc_recv_peek(consumer, &payload, &length);
    show('C', "ipc_recv_peek", status);
    if (status == IPC_OK) {
        show('C', "ipc_recv_release", ipc_recv_release(consumer));
    }
}

int main(int argc, char **argv)
{
    static const uint8_t generation[16] = {1};
    const ipc_config config = {CAPACITY, 64, IPC_NOTIFY_POLL, 0, 0};
    size_t size = 0;
    const bool flushing = argc == 2 && strcmp(argv[1], "flush") == 0;
    if (!flushing && (argc != 2 || strcmp(argv[1], "wait") != 0)) {
        fputs("Usage: ipc-steps wait|flush\n", stderr);
        return 64;
    }
    if (ipc_layout_size(&config, &stride, &size) != IPC_OK) {
        return 1;
    }
    header = aligned_alloc(64, size);
    if (header == NULL || ipc_region_initialize(header, size, &config, generation) != IPC_OK
        || ipc_endpoint_open_mem(header, size, generation, IPC_ROLE_PRODUCER, NULL, &producer) != IPC_OK
        || ipc_endpoint_open_mem(header, size, generation, IPC_ROLE_CONSUMER, NULL, &consumer) != IPC_OK) {
        return 1;
    }
    atomic_store(&header->lifecycle_state, IPC_STATE_RUNNING);
    show(' ', "", IPC_OK);
    put('A');
    put('B');
    put('C'); /* 兩格都用掉了，要等 Consumer 還 */
    if (flushing) {
        show('P', "ipc_send_flush", ipc_send_flush(producer));
    }
    take(); /* 沒有交，這裡就拿不到，兩邊都在等 */
    if (flushing) {
        put('C');
    }
    ipc_endpoint_close(consumer);
    ipc_endpoint_close(producer);
    free(header);
    return 0;
}
