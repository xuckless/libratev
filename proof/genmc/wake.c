// Target 5: notify by MSG_RING (uring.c: backend_notify's wake states, reap's NOTIFY_USER row and
// wait's rewake), the real uring.c and common.c over fake_ring.h, whose SEND_MSG_RING posts a CQE
// from the notifier's thread. One thread notifies three times or, as a race goes, once; the owner,
// meanwhile, waits as one that may block and reaps, then polls: waits that can't block
// (min_complete 0, max_ns 0) and reaps; the second of those, and the last wait, by ratev_driver_poll.
//
// Checked under RC11: no wake is lost. If a notify began after the owner's first wait returned, its
// next wait that may block finds a CQE to end it, or is made not to block: a notify whose CQE a
// reap took since that wait, or one skipped while a CQE that wait had seen was posted. And
// notifies coalesce: never more than two wake CQEs unreaped (one the reap took but hasn't freed yet,
// and one more), CQES = 2.

#define ENTRIES 2
#define CQES 2
static int ending;
// The last wait must not block on an empty CQ, if a notify is owed.
#define ENTERED(min) assert(!ending || (min) == 0 || __atomic_load_n(&ring.cq_tail, __ATOMIC_ACQUIRE) != __atomic_load_n(&ring.cq_head, __ATOMIC_RELAXED))
#include "fake_ring.h"

static int64_t h;

// One notify alone: with three, a later one's skip hides a loss of the first.
static int once;
// The owner's first wait returned; and it had before the last notify began.
static int waited, late;

static void *notifier(void *arg) {
    (void)arg;
    int n = __atomic_load_n(&once, __ATOMIC_RELAXED) ? 1 : 3;
    for (int k = 0; k < n; k++) {
        late = __atomic_load_n(&waited, __ATOMIC_ACQUIRE);
        assert(ratev_driver_notify(h) == 0);
    }
    return NULL;
}

int main(void) {
    h = ratev_driver_open(ENTRIES);
    assert(h >= 0);
    pthread_t thread;
    pthread_create(&thread, NULL, notifier, NULL);
    __atomic_store_n(&once, 1, __ATOMIC_RELAXED);
    assert(ratev_driver_wait_min(h, 1, 0, -1) >= 0);
    __atomic_store_n(&waited, 1, __ATOMIC_RELEASE);
    struct ratev_done done[CQES];
    assert(ratev_driver_reap(h, done, CQES) == 0);
    pthread_join(thread, NULL);
    assert(ratev_driver_wait_min(h, 0, 0, -1) >= 0);
    assert(ratev_driver_reap(h, done, CQES) == 0);
    assert(ratev_driver_poll(h, done, CQES, 1, 0, 0) == 0);
    ending = late;
    assert(ratev_driver_poll(h, done, CQES, 1, 0, -1) == 0);
    assert(ratev_driver_close(h) == 0);
    return 0;
}
