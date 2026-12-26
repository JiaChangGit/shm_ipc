/* 兩條執行緒各寫一個變數，再去讀對方寫的那個。寫完就讀，會不會兩邊都讀到舊的？
 *
 *   ipc-store-buffer            各跑一百萬回合，印出兩邊都讀到 0 的次數
 *   ipc-store-buffer 200000     自己指定回合數
 *
 * 第一行用一般的寫法（release 寫、acquire 讀），第二行用 seq_cst。
 * 每次跑的次數都不一樣；第二行一定是 0，不是 0 就回傳 1。
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* 各放在自己的 cache line，才不會因為擠在一起而變慢。 */
static struct { _Alignas(64) atomic_int value; } x, y, turn_a, turn_b;
static int strong;
static int rounds = 1000000;
static int seen_a, seen_b;

static int write_then_read(atomic_int *mine, atomic_int *theirs)
{
    if (strong) {
        atomic_store_explicit(mine, 1, memory_order_seq_cst);
        return atomic_load_explicit(theirs, memory_order_seq_cst);
    }
    atomic_store_explicit(mine, 1, memory_order_release);
    return atomic_load_explicit(theirs, memory_order_acquire);
}

static void *other(void *unused)
{
    (void)unused;
    for (int round = 1; round <= rounds; ++round) {
        while (atomic_load(&turn_a.value) != round) { }
        seen_b = write_then_read(&y.value, &x.value);
        atomic_store(&turn_b.value, round);
    }
    return NULL;
}

static int both_old(void)
{
    pthread_t thread;
    int count = 0;
    atomic_store(&turn_a.value, 0);
    atomic_store(&turn_b.value, 0);
    if (pthread_create(&thread, NULL, other, NULL) != 0) {
        return -1;
    }
    for (int round = 1; round <= rounds; ++round) {
        atomic_store(&x.value, 0);
        atomic_store(&y.value, 0);
        atomic_store(&turn_a.value, round);
        for (volatile int wait = round % 64; wait > 0; --wait) { } /* 讓兩邊在各種時間差相遇 */
        seen_a = write_then_read(&x.value, &y.value);
        while (atomic_load(&turn_b.value) != round) { }
        count += seen_a == 0 && seen_b == 0;
    }
    pthread_join(thread, NULL);
    return count;
}

int main(int argc, char **argv)
{
    if (argc == 2) {
        rounds = atoi(argv[1]);
    }
    if (argc > 2 || rounds < 1) {
        fputs("Usage: ipc-store-buffer [rounds]\n", stderr);
        return 64;
    }
    const int plain = both_old();
    strong = 1;
    const int fixed = both_old();
    printf("release/acquire: %d of %d rounds, both sides read the old value\n", plain, rounds);
    printf("seq_cst:         %d of %d rounds, both sides read the old value\n", fixed, rounds);
    return plain < 0 || fixed != 0;
}
