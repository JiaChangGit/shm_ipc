#include "runtime.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "FAIL ctrl_runtime line=%d expression=%s errno=%d\n", \
                __LINE__, #expression, errno); \
        goto cleanup; \
    } \
} while (0)

int main(void)
{
    int sockets[2] = {-1, -1};
    int exit_code = 1;
    uint8_t bytes[100];
    const uint8_t expected[16] = {
        0x44, 0x33, 0x22, 0x11, 0xdd, 0xcc, 0xbb, 0xaa,
        0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01
    };
    const size_t invalid_lengths[] = {1, 17, 100, 0};
    ipc_ctrl_frame frame;

    CHECK(ipc_sys_socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets) == 0);
    CHECK(ipc_ctrl_send(sockets[0], UINT32_C(0x11223344), UINT32_C(0xaabbccdd),
                        UINT64_C(0x0102030405060708)) == 0);
    CHECK(ipc_sys_recv(sockets[1], bytes, sizeof(bytes), MSG_TRUNC) == 16);
    CHECK(memcmp(bytes, expected, sizeof(expected)) == 0);

    CHECK(ipc_sys_send(sockets[0], expected, sizeof(expected), MSG_NOSIGNAL) == 16);
    CHECK(ipc_ctrl_recv(sockets[1], &frame, 0) == 1);
    CHECK(frame.type == UINT32_C(0x11223344));
    CHECK(frame.code == UINT32_C(0xaabbccdd));
    CHECK(frame.arg == UINT64_C(0x0102030405060708));

    memset(bytes, 0xa5, sizeof(bytes));
    for (size_t i = 0; i < sizeof(invalid_lengths) / sizeof(invalid_lengths[0]); ++i) {
        size_t length = invalid_lengths[i];
        frame = (ipc_ctrl_frame){.type=7, .code=8, .arg=9};
        CHECK(ipc_sys_send(sockets[0], bytes, length, MSG_NOSIGNAL) == (ssize_t)length);
        errno = 0;
        CHECK(ipc_ctrl_recv(sockets[1], &frame, 0) == -1);
        CHECK(errno == EPROTO);
        CHECK(frame.type == 7 && frame.code == 8 && frame.arg == 9);
    }
    errno = 0;
    CHECK(ipc_ctrl_recv(sockets[1], &frame, MSG_DONTWAIT) == -1);
    CHECK(errno == EAGAIN || errno == EWOULDBLOCK);

    CHECK(ipc_sys_close(sockets[0]) == 0);
    sockets[0] = -1;
    CHECK(ipc_ctrl_recv(sockets[1], &frame, 0) == 0);
    errno = 0;
    CHECK(ipc_ctrl_send(sockets[1], IPC_CTRL_START, 0, 0) == -1);
    CHECK(errno == EPIPE || errno == ECONNRESET);
    printf("PASS ctrl_runtime encode=LE16 decode=LE16 malformed=1,17,100,0 eof=OK no_sigpipe=OK\n");
    exit_code = 0;
cleanup:
    if (sockets[0] >= 0) (void)ipc_sys_close(sockets[0]);
    if (sockets[1] >= 0) (void)ipc_sys_close(sockets[1]);
    return exit_code;
}
