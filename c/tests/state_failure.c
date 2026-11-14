#include "internal.h"
#include <errno.h>
#include <stdio.h>

static unsigned wake_calls;

/* 只替這個測試執行檔注入錯誤；正式 L0 與共享 ABI 不受影響。 */
int __wrap_ipc_sys_futex_wake(_Atomic uint32_t *word, int count)
{
    (void)word;
    (void)count;
    ++wake_calls;
    errno = EIO;
    return -1;
}

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr,"FAIL state_failure line=%d\n",__LINE__); goto cleanup; } } while (0)

int main(void)
{
    ipc_session *session=NULL;
    ipc_config config={.capacity=2,.max_payload=64,.notify_mode=IPC_NOTIFY_COND};
    int result=1;
    CHECK(ipc_session_create(&config,&session)==IPC_OK);
    ipc_header *header=session->base;
    CHECK(ipc_session_transition_checked(session,IPC_STATE_RUNNING)==IPC_SYSTEM_ERROR);
    CHECK(wake_calls==2 && errno==EIO);
    CHECK(atomic_load(&header->lifecycle_state)==IPC_STATE_RUNNING);
    CHECK(atomic_load(&header->not_empty_epoch)==1 && atomic_load(&header->not_full_epoch)==1);
    CHECK(ipc_session_abort(session,7)==IPC_SYSTEM_ERROR);
    CHECK(wake_calls==4);
    CHECK(atomic_load(&header->lifecycle_state)==IPC_STATE_ABORTED);
    CHECK(atomic_load(&header->abort_reason)==7);
    CHECK(atomic_load(&header->not_empty_epoch)==2 && atomic_load(&header->not_full_epoch)==2);
    puts("PASS state_failure error=SYSTEM_ERROR wakes_attempted=4 state=ABORTED reason=7");
    result=0;
cleanup:
    ipc_session_destroy(session);
    return result;
}
