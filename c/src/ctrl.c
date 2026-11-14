#include "runtime.h"
#include <errno.h>
#include <string.h>
#include <sys/socket.h>

int ipc_ctrl_send(int fd, uint32_t type, uint32_t code, uint64_t arg)
{
    uint8_t bytes[16];
    for (unsigned i = 0; i < 4; ++i) {
        bytes[i] = (uint8_t)(type >> (8U * i));
        bytes[i + 4] = (uint8_t)(code >> (8U * i));
    }
    for (unsigned i = 0; i < 8; ++i) bytes[i + 8] = (uint8_t)(arg >> (8U * i));
    ssize_t n = ipc_sys_send(fd, bytes, sizeof(bytes), MSG_NOSIGNAL);
    if (n == (ssize_t)sizeof(bytes)) return 0;
    if (n >= 0) errno = EPROTO;
    return -1;
}

int ipc_ctrl_recv(int fd, ipc_ctrl_frame *frame, int flags)
{
    uint8_t bytes[17];
    ssize_t n = ipc_sys_recv(fd, bytes, sizeof(bytes), flags | MSG_TRUNC);
    if (n < 0) return -1;
    if (n == 0) {
        struct pollfd peer = {.fd=fd, .events=POLLIN|POLLRDHUP};
        if (ipc_sys_poll(&peer, 1, 0) < 0) return -1;
        if ((peer.revents & (POLLHUP|POLLRDHUP)) != 0) return 0;
        errno=EPROTO;
        return -1;
    }
    if (n != 16) { errno = EPROTO; return -1; }
    memset(frame, 0, sizeof(*frame));
    for (unsigned i = 0; i < 4; ++i) {
        frame->type |= (uint32_t)bytes[i] << (8U * i);
        frame->code |= (uint32_t)bytes[i + 4] << (8U * i);
    }
    for (unsigned i = 0; i < 8; ++i) frame->arg |= (uint64_t)bytes[i + 8] << (8U * i);
    return 1;
}

uint64_t ipc_now_ns(void)
{
    struct timespec now;
    if (ipc_sys_clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

int ipc_sleep_ns(uint64_t ns)
{
    struct timespec request = {(time_t)(ns / UINT64_C(1000000000)),
                               (long)(ns % UINT64_C(1000000000))};
    int result = ipc_sys_clock_nanosleep(CLOCK_MONOTONIC, 0, &request, NULL);
    if (result != 0) { errno = result; return -1; }
    return 0;
}

void ipc_json_string(FILE *stream, const char *text)
{
    fputc('"', stream);
    for (const unsigned char *p = (const unsigned char *)text; *p != 0; ++p) {
        if (*p == '"' || *p == '\\') { fputc('\\', stream); fputc(*p, stream); }
        else if (*p < 32) fprintf(stream, "\\u%04x", (unsigned)*p);
        else fputc(*p, stream);
    }
    fputc('"', stream);
}

const char *ipc_status_name(int status)
{
    static const char *const names[] = {"OK", "WOULD_BLOCK", "TIMEOUT", "END_OF_STREAM",
        "SHUTTING_DOWN", "INVALID_ARGUMENT", "INVALID_STATE", "ABI_MISMATCH",
        "SESSION_ABORTED", "PROTOCOL_ERROR", "SYSTEM_ERROR", "PEER_LOST"};
    return status >= 0 && (size_t)status < sizeof(names)/sizeof(names[0])
           ? names[status] : "UNKNOWN";
}
