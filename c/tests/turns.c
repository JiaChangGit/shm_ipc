/* 由外面決定兩個程式誰先走。網頁 web/ 的每一步都是用它錄的。
 *
 *   ipc-turns count bare KWKKWW
 *
 * K 是廚房（寫入者），W 是外場（讀取者）。兩邊是真的兩個程序，共用一塊真的記憶體；
 * 每個字母放行一邊走一步，走完印一行 JSON，寫著記憶體裡現在是什麼。
 * 走到一半不能走的那一邊，結束碼是 2。
 */
#include "ipc_sys.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

enum { SHELF = 8, FULL = 5, TRAY = 8, TABLE = 4, PIECES = TRAY + TABLE, WAIT_MS = 2000 };

/* 兩個程式都看得到的那一塊。 */
typedef struct shared {
    _Atomic uint32_t dish[SHELF]; /* 架上每一格有沒有餐 */
    _Atomic uint32_t count;       /* 牌子：架上有幾份 */
    _Atomic uint32_t put;         /* 放過幾份，只有廚房會改 */
    _Atomic uint32_t taken;       /* 拿走幾份，只有外場會改 */
    _Atomic uint32_t bell;        /* 鈴的號碼 */
    _Atomic uint32_t pieces;      /* 單子：這一份有幾顆 */
    char food[PIECES];
} shared;

/* 外場自己的東西：托盤，緊接著放桌號。廚房看不到，也碰不到。 */
typedef struct own {
    char tray[TRAY];
    char table[TABLE];
} own;

typedef struct message {
    char kind;     /* r：停在下一步之前。s：要去睡了。d：走完了 */
    char step[8];
    int32_t note;  /* 自己記著的數字，-1 是沒有 */
    int32_t woke;  /* 喊人叫醒了幾個，-1 是沒有喊 */
    char own[PIECES];
} message;

typedef struct side {
    pid_t pid;
    int fd;
    message last;
    bool asleep;
} side;

static shared *m;
static own mine = {.table = {'N', 'o', '.', '7'}};
static int control;
static int32_t note = -1, woke = -1;

static void tell(char kind, const char *name)
{
    message out = {.kind = kind, .note = note, .woke = woke};
    memcpy(out.step, name, strnlen(name, sizeof(out.step) - 1U));
    memcpy(out.own, &mine, sizeof(mine));
    if (ipc_sys_send(control, &out, sizeof(out), MSG_NOSIGNAL) != (ssize_t)sizeof(out)) {
        _exit(3);
    }
    woke = -1;
}

/* 說「我停在這一步之前」，等到放行才往下走。 */
static void step(const char *name)
{
    char go;
    tell('r', name);
    if (ipc_sys_recv(control, &go, 1, 0) != 1) {
        _exit(3);
    }
}

static void sleep_if(_Atomic uint32_t *word, uint32_t expected)
{
    tell('s', "sleep");
    if (ipc_sys_futex_wait(word, expected, NULL) < 0 && errno != EAGAIN) {
        _exit(4);
    }
}

static void wake(_Atomic uint32_t *word)
{
    woke = ipc_sys_futex_wake(word, 1);
}

/* 一個一個搬，搬幾個完全聽 count 的。noinline 讓編譯器看不到托盤只有 8 格。 */
static __attribute__((noinline)) void copy(char *to, const char *from, uint32_t count)
{
    volatile char *out = to;
    for (uint32_t i = 0; i < count && i < PIECES; i++) {
        out[i] = from[i];
    }
}

/* 網頁會把下面每個函式的內容拿去顯示，step 那幾行除外。 */

static void count_bare_kitchen(void)
{
    step("put");
    m->dish[5] = 1;
    step("look");
    uint32_t seen = m->count;
    note = (int32_t)seen;
    step("write");
    m->count = seen + 1;
}

static void count_bare_waiter(void)
{
    step("take");
    m->dish[0] = 0;
    step("look");
    uint32_t seen = m->count;
    note = (int32_t)seen;
    step("write");
    m->count = seen - 1;
}

static void count_guarded_kitchen(void)
{
    step("put");
    m->dish[5] = 1;
    step("look");
    uint32_t seen = m->put;
    note = (int32_t)seen;
    step("write");
    m->put = seen + 1;
}

static void count_guarded_waiter(void)
{
    step("take");
    m->dish[0] = 0;
    step("look");
    uint32_t seen = m->taken;
    note = (int32_t)seen;
    step("write");
    m->taken = seen + 1;
}

static void sleep_bare_kitchen(void)
{
    step("put");
    m->dish[0] = 1;
    step("call");
    wake(&m->bell);
}

static void sleep_bare_waiter(void)
{
    for (;;) {
        step("look");
        if (m->dish[0] == 1) break;
        step("sleep");
        sleep_if(&m->bell, m->bell);
    }
    step("take");
    m->dish[0] = 0;
}

static void sleep_guarded_kitchen(void)
{
    step("put");
    m->dish[0] = 1;
    step("ring");
    m->bell += 1;
    step("call");
    wake(&m->bell);
}

static void sleep_guarded_waiter(void)
{
    for (;;) {
        step("mark");
        uint32_t number = m->bell;
        note = (int32_t)number;
        step("look");
        if (m->dish[0] == 1) break;
        step("sleep");
        sleep_if(&m->bell, number);
    }
    step("take");
    m->dish[0] = 0;
}

static void length_kitchen(void)
{
    step("wrong");
    m->pieces = 12;
    step("fix");
    m->pieces = 4;
}

static void length_bare_waiter(void)
{
    step("check");
    if (m->pieces > TRAY) return;
    step("carry");
    copy(mine.tray, m->food, m->pieces);
}

static void length_guarded_waiter(void)
{
    step("copy");
    uint32_t pieces = m->pieces;
    note = (int32_t)pieces;
    step("check");
    if (pieces > TRAY) return;
    step("carry");
    copy(mine.tray, m->food, pieces);
}

static const struct scene {
    const char *name, *version;
    void (*kitchen)(void);
    void (*waiter)(void);
} scenes[] = {
    {"count", "bare", count_bare_kitchen, count_bare_waiter},
    {"count", "guarded", count_guarded_kitchen, count_guarded_waiter},
    {"sleep", "bare", sleep_bare_kitchen, sleep_bare_waiter},
    {"sleep", "guarded", sleep_guarded_kitchen, sleep_guarded_waiter},
    {"length", "bare", length_kitchen, length_bare_waiter},
    {"length", "guarded", length_kitchen, length_guarded_waiter},
};

static _Noreturn void fail(const char *what)
{
    (void)fprintf(stderr, "FAIL %s errno=%d\n", what, errno);
    exit(1); /* 兩個程式會跟著結束，見 start 的 pdeathsig */
}

static side start(void (*program)(void))
{
    int pair[2];
    side out = {0};
    if (ipc_sys_socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) {
        fail("socketpair");
    }
    out.pid = ipc_sys_fork();
    if (out.pid < 0) {
        fail("fork");
    }
    if (out.pid == 0) {
        control = pair[1];
        (void)ipc_sys_close(pair[0]);
        if (ipc_sys_prctl_pdeathsig(SIGKILL) != 0) {
            _exit(3);
        }
        program();
        tell('d', "done");
        _exit(0);
    }
    (void)ipc_sys_close(pair[1]);
    out.fd = pair[0];
    return out;
}

static bool heard(side *who, int timeout_ms)
{
    struct pollfd ready = {.fd = who->fd, .events = POLLIN};
    if (ipc_sys_poll(&ready, 1, timeout_ms) != 1) {
        return false;
    }
    if (ipc_sys_recv(who->fd, &who->last, sizeof(who->last), 0) != (ssize_t)sizeof(who->last)) {
        fail("a side stopped by itself");
    }
    return true;
}

static bool blocked(pid_t pid)
{
    char path[32], text[128] = "";
    (void)snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE *file = fopen(path, "r");
    if (file == NULL || fgets(text, sizeof(text), file) == NULL) {
        fail("read /proc");
    }
    (void)fclose(file);
    const char *end = strrchr(text, ')');
    return end != NULL && end[1] == ' ' && end[2] == 'S';
}

/* 等這一邊停在下一步、走完，或真的睡著。
 * 說完「要去睡了」之後，如果沒睡成，它會先送出下一則訊息才停下來等；
 * 所以看到它停住、又沒有新訊息，就是睡在 futex 裡。 */
static void settle(side *who)
{
    if (!heard(who, WAIT_MS)) {
        fail("no answer");
    }
    if (who->last.kind != 's') {
        return;
    }
    for (int tries = 0; tries < WAIT_MS; tries++) {
        const bool stopped = blocked(who->pid);
        if (heard(who, stopped ? 0 : 1)) {
            return;
        }
        if (stopped) {
            who->asleep = true;
            return;
        }
    }
    fail("neither asleep nor awake");
}

static void print_side(const char *name, const side *who)
{
    printf(",\"%s\":{\"at\":\"%s\",\"note\":%" PRId32 "}", name,
           who->asleep ? "asleep" : who->last.step, who->last.note);
}

static void print_state(const side *kitchen, const side *waiter, int32_t woken)
{
    printf("{\"dish\":[");
    for (int i = 0; i < SHELF; i++) {
        printf("%s%" PRIu32, i == 0 ? "" : ",", m->dish[i]);
    }
    printf("],\"count\":%" PRIu32 ",\"put\":%" PRIu32 ",\"taken\":%" PRIu32 ",\"bell\":%" PRIu32
           ",\"pieces\":%" PRIu32 ",\"woke\":%" PRId32 ",\"own\":\"",
           m->count, m->put, m->taken, m->bell, m->pieces, woken);
    for (int i = 0; i < PIECES; i++) {
        const char c = waiter->last.own[i];
        (void)putchar(c == '\0' ? '_' : c);
    }
    (void)putchar('"');
    print_side("K", kitchen);
    print_side("W", waiter);
    printf("}\n");
}

int main(int argc, char **argv)
{
    const struct scene *scene = NULL;
    for (size_t i = 0; argc == 4 && i < sizeof(scenes) / sizeof(scenes[0]); i++) {
        if (strcmp(argv[1], scenes[i].name) == 0 && strcmp(argv[2], scenes[i].version) == 0) {
            scene = &scenes[i];
        }
    }
    if (scene == NULL || strspn(argv[3], "KW") != strlen(argv[3])) {
        (void)fprintf(stderr, "usage: ipc-turns count|sleep|length bare|guarded [KW]*\n");
        return 64;
    }
    /* 和引擎一樣用 memfd：一塊沒有名字的共享記憶體，用完自己消失。 */
    const int fd = ipc_sys_memfd_create("turns", MFD_CLOEXEC);
    if (fd < 0 || ipc_sys_ftruncate(fd, sizeof(*m)) != 0) {
        fail("memfd");
    }
    m = ipc_sys_mmap(NULL, sizeof(*m), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        fail("mmap");
    }
    if (strcmp(scene->name, "count") == 0) {
        for (int i = 0; i < FULL; i++) {
            m->dish[i] = 1;
        }
        m->count = FULL;
        m->put = FULL;
    }
    m->pieces = 4;
    memset(m->food, '*', sizeof(m->food)); /* 一個 * 是一顆水餃 */

    side both[2] = {start(scene->kitchen), start(scene->waiter)};
    side *kitchen = &both[0], *waiter = &both[1];
    settle(kitchen);
    settle(waiter);
    print_state(kitchen, waiter, -1);
    for (const char *turn = argv[3]; *turn != '\0'; turn++) {
        side *who = *turn == 'K' ? kitchen : waiter;
        if (who->asleep || who->last.kind == 'd') {
            (void)fprintf(stderr, "%c cannot move\n", *turn);
            return 2;
        }
        if (ipc_sys_send(who->fd, "g", 1, MSG_NOSIGNAL) != 1) {
            fail("go");
        }
        settle(who);
        const int32_t woken = who->last.woke;
        if (woken > 0) { /* 核心說叫醒了一個，等它真的醒來 */
            waiter->asleep = false;
            settle(waiter);
        }
        print_state(kitchen, waiter, woken);
    }
    return 0;
}
