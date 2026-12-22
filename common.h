// The backend-independent half of the driver (CONTRACT.md §4-§7, §12): the handle table
// with generations and owner threads, the fd bitmap, the held table keyed by the low 32
// bits of a user, the size-class buffers, push's checks and take. common.c defines them;
// each backend (uring.c, kqueue.c) supplies the hooks at the bottom. Not part of the ABI: bindings see only ratev.h.

#ifndef RATEV_COMMON_H
#define RATEV_COMMON_H

#include "ratev.h"

// Where an op's bytes go, by opcode.
enum data {
    NO_DATA,   // none
    IN_LEN,    // input bytes
    IN_PEER,   // input: exactly a ratev_addr, held as the OS's sockaddr, whose length the OS
               // takes apart from the buffer (CONNECT)
    IN_MSG,    // input: the payload, then a ratev_addr; held as a head, then the payload (SENDTO)
    OUT_MSG,   // output: a head, then a buffer of op->len bytes (RECVFROM)
    IN_META,   // input: the payload, then a ratev_dgram; held as a struct mhead, then the payload (SENDMSG)
    OUT_META,  // output: a struct mhead, then a buffer of op->len bytes (RECVMSG)
    IN_PIECES, // input: ratev_pieces, of lent buffers; held as a struct pieces (SENDV)
    IN_PIECES_META, // input: ratev_pieces, then a ratev_dgram; held as a struct mhead, then a struct pieces (SENDMSG_ZC)
    IN_TIME,   // exactly 16 input bytes: int64_t seconds, nanoseconds (TIMEOUT)
    OUT_LEN,   // output: a buffer of op->len bytes
    IN_PATH,   // input: a path ending in its only NUL, and op->len its RATEV_O_* flags (OPENAT)
    OUT_STAT,  // output: STAT_ROOM bytes, for the OS's own stat; reaped as a struct ratev_stat (STATX)
    HOW,       // op->len is the halves to end, RATEV_SHUT_* (SHUTDOWN)
    EVENTS,    // op->len is the events to wait for, RATEV_POLL_* (POLL)
    KEY,       // op->addr is a user value (CANCEL's target)
};

// What the contract says of each opcode, whatever the backend: where its bytes go, whether
// it closes op->fd, how many bytes take_msg reports of it (a ratev_msg: the flags, RECVFROM's
// sender too; a ratev_dgram; 0: none), and how many bytes of head its held data begins with,
// before the payload. A new opcode is one row here, one in ratev.h and one in each backend's
// own table.
extern const struct opcode {
    enum data data;
    uint16_t closes;
    uint16_t gathers; // its bytes are a struct pieces'
    uint32_t reports;
    uint32_t head;
} OPCODES[RATEV_OPCODES];
#define GATHERS(opcode) OPCODES[opcode].gathers
// Whether the OS may keep an op's bytes after it completes.
#define ZERO_COPY(opcode) ((opcode) == RATEV_SEND_ZC || (opcode) == RATEV_SENDMSG_ZC)

// The user value the driver keeps for its own wake. reap never returns it, and push
// refuses it.
#define NOTIFY_USER UINT64_MAX
// [uring]: an op with data goes to the kernel with this bit set in its user value, so its
// own completion is told apart from another op's with the same user. Every backend
// refuses the users it makes, so a binding runs on all (CONTRACT.md §7).
#define DATA_TAG (UINT64_C(1) << 31)
// [uring]: the user of the cancel a CLOSE queues ahead of itself; reap drops its completion.
// User 0 tagged: push refuses tagged users, and user 0 holds no data, so no op of a
// binding's has it in the kernel and no held slot is its.
#define CUT_USER DATA_TAG
// [uring]: the low 32 bits of the user a READABLE or a POLL has in the kernel; the high ones are its
// record's index. Refused like the tagged ones, the next below it.
#define POLL_USER (DATA_TAG + RATEV_MAX_HELD)
#define TAGGED(user) ((uint32_t)(user) >= DATA_TAG && (uint32_t)(user) < DATA_TAG + RATEV_MAX_HELD)

// The start of the held bytes of an op with a peer (SENDTO, RECVFROM), before its payload:
// the peer as the OS's sockaddr, and room for the backend's own records of the call, which
// must stay put while the OS has the op. Backends write `addr_len` of a RECVFROM by the
// time its completion is reaped; take_msg reads it.
struct head {
    _Alignas(16) uint8_t addr[128]; // a sockaddr: SENDTO's destination, RECVFROM's sender
    int32_t addr_len;               // its length; RECVFROM: the room, then the sender's
    _Alignas(16) uint8_t os[112];   // uring, kqueue: a msghdr and an iovec; iocp: unused
};
_Static_assert(sizeof(struct head) == RATEV_MAX_DATA - RATEV_MAX_DATAGRAM, "a head is what a datagram op gives up");

// The held head of SENDMSG and RECVMSG: a head, and the control messages (cmsgs) that carry a
// datagram's metadata, in the OS's layout. SENDMSG's are built at push (to_control); a RECVMSG's
// room is CONTROL bytes, and backends write what the OS filled in back into `control_len` by the
// time its completion is reaped, for take_msg (from_control).
#define CONTROL 240
struct mhead {
    struct head head;
    uint32_t control_len;
    _Alignas(16) uint8_t control[CONTROL];
};
_Static_assert(sizeof(struct mhead) == RATEV_MAX_DATA - RATEV_MAX_DATAGRAM_MSG, "an mhead is what SENDMSG gives up");

// SENDMSG's metadata as the OS's control messages, in `control` (CONTROL bytes) with their length
// in *len, for `payload` bytes: 0, -RATEV_EOPNOTSUPP (what the OS can't send: GSO, a TOS or a
// source), -RATEV_EINVAL (a segment above 65535, a source of another family than INET or INET6).
// And back: a RECVMSG's control messages of `len` bytes into `dgram`'s segment, tos, local and
// ifindex. socket.c, for every backend.
/*@ requires \valid_read(dgram) && \valid(control + (0 .. CONTROL - 1)) && \valid(len);
    requires \separated(control + (0 .. CONTROL - 1), len);
    assigns control[0 .. CONTROL - 1], *len;
    ensures \result == 0 || \result == -RATEV_EOPNOTSUPP || \result == -RATEV_EINVAL;
    ensures \result == 0 ==> *len <= CONTROL;
*/
int to_control(const struct ratev_dgram *dgram, size_t payload, uint8_t *control, uint32_t *len);
/*@ requires \valid_read(control + (0 .. CONTROL - 1)) && \valid(dgram);
    assigns *dgram;
*/
void from_control(const uint8_t *control, uint32_t len, struct ratev_dgram *dgram);

// The fds a Unix socket's peer sent along (SCM_RIGHTS), which the OS made this process's: those in
// the first `len` bytes of a RECVMSG's control messages, into `fds`, and how many. socket.c, POSIX's.
#define RIGHTS (CONTROL / sizeof(int))
/*@ requires \valid_read(control + (0 .. CONTROL - 1)) && \valid(fds + (0 .. RIGHTS - 1));
    requires \separated(control + (0 .. CONTROL - 1), fds + (0 .. RIGHTS - 1));
    assigns fds[0 .. RIGHTS - 1];
    ensures 0 <= \result <= RIGHTS;
*/
int rights(const uint8_t *control, uint32_t len, int *fds);

// The longest Unix socket path the OS takes, with no NUL: sockaddr_un's sun_path (socket.c
// checks it).
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define UNIX_PATH 104u
#else
#define UNIX_PATH 108u
#endif

// `ratev` as the OS's sockaddr in `addr` (128 bytes) with its length in *len: 0;
// -RATEV_EAFNOSUPPORT for a family that is no RATEV_AF_*, or NONE; -RATEV_EINVAL for a Unix
// path longer than UNIX_PATH. And back, for a sockaddr of `len` bytes, into a whole struct
// ratev_addr. socket.c, for every backend.
/*@ requires \valid_read(ratev);
    requires \valid((uint8_t *)addr + (0 .. 127)) && \valid(len);
    requires \separated((uint8_t *)addr + (0 .. 127), len);
    assigns ((uint8_t *)addr)[0 .. 127], *len;
    ensures \result == 0 || \result == -RATEV_EAFNOSUPPORT || \result == -RATEV_EINVAL;
    ensures \result == -RATEV_EAFNOSUPPORT <==> \old(ratev->family) == RATEV_AF_NONE || \old(ratev->family) > RATEV_AF_UNIX;
    ensures \result == -RATEV_EINVAL <==> \old(ratev->family) == RATEV_AF_UNIX && \old(ratev->len) > UNIX_PATH;
    ensures \result == 0 ==> 0 < *len <= 128;
*/
int to_sockaddr(const struct ratev_addr *ratev, void *addr, int32_t *len);
/*@ requires \valid_read((uint8_t *)addr + (0 .. 127)) && \valid(ratev);
    assigns *ratev;
    ensures ratev->family <= RATEV_AF_UNIX && ratev->len <= UNIX_PATH;
*/
void from_sockaddr(const void *addr, int32_t len, struct ratev_addr *ratev);

// STATX's held room: the OS's stat (Linux's struct statx, 256 bytes) goes there, and its struct
// ratev_stat over its start once reaped.
#define STAT_ROOM 256u

// RATEV_SHUT_* as shutdown(2)'s `how`: SHUT_RD, SHUT_WR, SHUT_RDWR, and Winsock's SD_*, are 0, 1, 2
// (posix.c and iocp.c assert it).
#define SHUT_NATIVE(halves) ((int)((halves) - 1))

// The events a READABLE or a POLL waits for: READABLE is the POLL for READ, and ignores its op->len.
#define POLL_EVENTS(op) ((op)->opcode == RATEV_READABLE ? RATEV_POLL_READ : (uint32_t)(op)->len)
// Of the events that hold, those that end an op waiting for `events`: 0, it waits on.
#define POLL_ENDS(events, hold) ((hold) & ((events) | RATEV_POLL_ERROR | RATEV_POLL_HUP))

// The ops that are one plain call on POSIX, for the readiness backends (epoll, kqueue). Files,
// blocking: OPENAT of the path in `bytes` with RATEV_O_* `flags` and the mode in `offset`, FSYNC of
// fd with `flags`, STATX of fd into `bytes` (STAT_ROOM), FTRUNCATE of fd to `offset`. And SHUTDOWN of
// fd's `flags` halves, which never waits. Their result. And the RATEV_O_* flags push let through, as
// open(2)'s (close-on-exec), for io_uring's OPENAT too. posix.c.
int32_t plain_op(uint32_t opcode, int fd, uint8_t *bytes, uint64_t flags, uint64_t offset);
int open_flags(uint64_t flags);

// Closes the fds that came with a RECVMSG that succeeded (rights): no binding can see them, so a
// peer could use up the process's. posix.c.
void close_rights(const struct mhead *m);

// WRITE's call for the readiness backends: write(2) at `offset` (UINT64_MAX, or a pipe or socket: the
// current position), but never a SIGPIPE. posix.c.
int64_t write_op(int fd, const uint8_t *bytes, size_t len, uint64_t offset);

// When an op whose fd can't tell when it may go on tries again, on ratev_clock_ns: after a pause twice
// its last one, *pause (0: none yet), which this moves on. The first is 1/16 ms, the most 1 ms, and
// `others`, how many of the driver's ops pause already, add 1/32 ms each, so that together they try at
// most 32 times a millisecond (NERFS.md #33). posix.c, for every backend of its.
uint64_t pause_until(uint32_t *pause, uint32_t others);

// How often the library closed fd, by ratev_close or any driver's CLOSE: between begin_close and
// end_close, counted before the close, so an unchanged count there means the number names the same file still
// (unless the caller closed it another way). posix.c.
// By fd modulo the table: past Linux's default nr_open two numbers share a count, which only
// refuses a resend too many. Inline: a push reads it.
#ifndef CLOSE_COUNTS
#define CLOSE_COUNTS (1u << 20)
#endif
extern uint32_t fd_closes[CLOSE_COUNTS];
static inline uint32_t *closes_of(int fd) {
    return &fd_closes[(uint32_t)fd % CLOSE_COUNTS];
}

// A close of any fd goes between these two, on any thread, many at once: closes don't keep each other
// out, only an open or a close of a driver, and a resend, which must know that no number they are
// about is closed meanwhile. begin_close names the fd to them, and waits while one of them runs;
// end_close gets what it gave. posix.c.
uint32_t *begin_close(int fd);
void end_close(uint32_t *closer);

// The other side, under `table_lock`: from stop_closes to let_closes no close begins. Those that had begun,
// stop_closes gives how many, go on, however long they linger, and is_closing(fd) says whether any such
// named fd, then or since finished; await_closes waits for those of a live driver's fds, which only a caller's mistake
// closes, and which are refused, so it never waits long. forget_closes: a forked child's, which has none
// of the threads that were closing.
uint32_t stop_closes(void);
int is_closing(int fd);
void await_closes(const int fds[2]);
void let_closes(void);
void forget_closes(void);

// Op buffers come in size classes: class k holds 2^(MIN_SHIFT + k) bytes, up to
// RATEV_MAX_DATA. take keeps up to SPARE_BYTES of them per driver, and up to SPARES of each
// class, for push to reuse, which saves a malloc and a free per op. Only ops already reaped
// give theirs back.
#define MIN_SHIFT 6
#define CLASSES 21
#define SPARE_BYTES (4u << 20)
#define SPARES 256
// The entries a held or lent table starts with: it doubles from there (held_slot, lent_room).
#define FIRST_CAP 64

// An op with data's held bytes: the OS has them (IN_OS); its completion was reaped but the OS
// still reads them (NOTIFYING: a SEND_ZC until its notification); or the OS let go (FREED),
// so take may free them.
enum hold { IN_OS, NOTIFYING, FREED };

// The bytes of one op with data, until take frees them. Indexed by the low 32 bits of
// the op's user value.
struct held {
    uint64_t user;
    uint8_t *bytes; // NULL: the slot is free; of a lent buffer, where in it the op's begin (push_buf_at)
    size_t len;
    int output;     // take copies bytes out
    uint32_t msg;   // the bytes begin with a head of this many bytes: struct head (SENDTO, RECVFROM),
                    // struct mhead (SENDMSG, RECVMSG), or 0
    enum hold phase; // axiom: take frees only once the OS is done (FREED)
    int32_t result; // the op's result, once reaped: an output op's count of arrived bytes
    uint32_t op;    // the backend's own name for the op holding the bytes, if it needs one
    uint32_t lent;  // the bytes are lent buffer `lent - 1` (push_buf), or 0: the driver's own
    uint32_t class; // the driver's own: their pool class
    uint32_t opcode;
    uint32_t flags; // RATEV_MSG_* of an op that reports them, from reaped
    // [uring] a SEND_ZC's notifications still to come: +1 for each CQE with IORING_CQE_F_MORE,
    // -1 for each notification, whichever comes first, so the bytes are freed only at 0.
    int32_t notifs;
};

// A lent buffer's life (CONTRACT.md §6, "Lent buffers"): UNLENT entries are free and linked
// through `next`; a LENT one is the caller's to read and write; a HELD one is op `user`'s, in
// its held slot, until take or take_buf makes it LENT again; a SENDING one is read by `sends` pieces of
// SENDVs, whose held data names it, until the last is taken. Whether the OS still has a HELD
// one is its held slot's business, not the entry's.
enum lent_phase { UNLENT, LENT, HELD, SENDING };
struct lent {
    uint8_t *bytes;
    size_t size;     // what the caller may use
    uint64_t serial; // the top of its id
    uint64_t user;   // HELD: the op's
    uint32_t class;  // the bytes' pool class
    uint32_t next;   // UNLENT: the next free entry, or LENT_NONE
    enum lent_phase phase;
    uint32_t sends;  // SENDING: how many pieces of held SENDVs name it
};

// Bytes as the OS's own calls take them: a WSABUF on Windows, else an iovec (checked in the backends).
struct slice {
#ifdef _WIN32
    unsigned long len;
    char *bytes;
#else
    void *bytes;
    size_t len;
#endif
};
// A SENDV's held data: its pieces' bytes and their lent entries.
struct pieces {
    _Alignas(16) uint8_t os[64]; // uring: a msghdr
    uint32_t count;
    uint32_t entries[RATEV_MAX_PIECES];
    _Alignas(16) struct slice slices[RATEV_MAX_PIECES]; // last: only `count` of them are held
};
// The held bytes of a SENDV of `count` pieces.
#define PIECES_SIZE(count) (sizeof(struct pieces) - (RATEV_MAX_PIECES - (count)) * sizeof(struct slice))
_Static_assert(PIECES_SIZE(0) == offsetof(struct pieces, slices), "nothing follows the last slice");
#define LENT_NONE UINT32_MAX
// A lent buffer's id: serial << 30 | the driver's handle slot << 20 | its entry, never 0. The
// slot makes every other live driver's ids miss; serials go on across a slot's opens, so a
// closed driver's ids miss too, until 2^34 - 1 more buffers were lent on that slot.
#define LENT_SERIALS ((UINT64_C(1) << 34) - 1)

// The part of every backend's driver that common.c keeps. Each backend's
// `struct ratev_driver` begins with it, so a pointer to one is a pointer to the other.
struct shared {
    int fds[2]; // the driver's own fds, in the bitmap; a backend with one gives it twice
    struct held *held;
    size_t held_cap;
    // Freed buffers by size class, a stack each, for push to reuse.
    uint8_t *spare[CLASSES * SPARES]; // class k's from k * SPARES
    uint32_t spares[CLASSES];
    size_t spare_bytes;
    // Lent buffers by entry, and the head of the UNLENT ones' list.
    struct lent *lent;
    size_t lent_cap;
    uint32_t lent_free;
    uint32_t slot;        // the handle's slot, in every lent id
    uint64_t lent_serial; // the last lent id's serial
    // ratev_driver_info's. The backend sets the first two at open, and adds to `idle_ns` the time its
    // waits block, once `timed`: only a caller that asks pays for the clock.
    uint32_t backend;
    int32_t fallback;
    int timed;
    uint64_t idle_ns;
};

// The handle table's size: at most this many drivers at once, and a slot fits 10 bits of a
// lent id.
#define DRIVERS 1024

#ifdef __FRAMAC__
#include "proof/proof.h"
#endif

// Held slot i and lent entry i of driver d, as macros, not predicates: inline, each states
// its entry's value read from memory, which is the term a prover matches a write against.
#define held_ok(d, i) held_val((d)->held[i], i, d, (d)->held, (d)->held_cap, (d)->lent, (d)->lent_cap)
#define spare_ok(d, k, j) spare_val((d)->spare[j], k, d, (d)->held, (d)->held_cap, (d)->lent, (d)->lent_cap)
#define lent_ok(d, i) lent_val((d)->lent[i], d, (d)->held, (d)->held_cap, (d)->lent, (d)->lent_cap)

// A lent buffer is HELD exactly while the slot of op `user` names it: each names the other,
// so no two slots share a lent buffer, and release can give one back (LENT) knowing no
// other op has it.
#define lent_linked(d, i) ((d)->held[i].bytes != \null && (d)->held[i].lent != 0 ==> \
    (d)->lent[(d)->held[i].lent - 1].phase == HELD && (d)->lent[(d)->held[i].lent - 1].user == (d)->held[i].user)
#define held_linked(d, k) ((d)->lent[k].phase == HELD ==> (uint32_t)(d)->lent[k].user < (d)->held_cap && \
    (d)->held[(uint32_t)(d)->lent[k].user].bytes != \null && (d)->held[(uint32_t)(d)->lent[k].user].user == (d)->lent[k].user && \
    (d)->held[(uint32_t)(d)->lent[k].user].lent == k + 1)
// The free list's head is UNLENT, so lend never hands out an entry that is lent.
#define free_head(d) ((d)->lent_free == LENT_NONE || (d)->lent[(d)->lent_free].phase == UNLENT)
/*@ // What every function of common.c keeps true of a driver (docs/DRIVER_PROOFS.md). The
    // per-entry predicates take an entry's value and the table's place, not memory, so a
    // write elsewhere keeps them by congruence.

    // `n` bytes at `p` that the driver may write: none of them is the driver's struct `d`,
    // its held table (`hc` at `hb`) or its lent table (`lc` at `lb`).
    predicate buf_in(uint8_t *p, integer n, struct shared *d, struct held *hb, integer hc, struct lent *lb, integer lc) =
        \valid(p + (0 .. n - 1)) &&
        (n > 0 ==> \base_addr(p) != \base_addr(d) && \base_addr(p) != \base_addr(hb) && \base_addr(p) != \base_addr(lb)) &&
        \separated(p + (0 .. n - 1), d) &&
        \separated(p + (0 .. n - 1), hb + (0 .. hc - 1)) &&
        \separated(p + (0 .. n - 1), lb + (0 .. lc - 1));

    // The bytes an op with data holds: its opcode's head first (OPCODES[].head), then len.
    logic integer held_size(struct held h) = h.len + h.msg;

    // A whole block of pool class k from malloc: what the pool gives and takes back, so a buffer
    // goes back to the class it came from.
    predicate block(uint8_t *p, integer k) =
        0 <= k < CLASSES && \offset(p) == 0 && \block_length(p) == 1 << (MIN_SHIFT + k);

    // An op that gathers holds a struct pieces, of one piece at least.
    predicate gathers_len(integer opcode, integer len) = OPCODES[opcode].gathers != 0 ==> PIECES_SIZE(1) <= len <= PIECES_SIZE(RATEV_MAX_PIECES);

    // Held slot i: free, or op `user`'s, with its user's low 32 bits as its index and its
    // bytes the driver's to write: its own, or lent buffer `lent - 1`'s.
    predicate held_val(struct held h, integer i, struct shared *d, struct held *hb, integer hc, struct lent *lb, integer lc) =
        h.bytes != \null ==>
            (uint32_t)h.user == i &&
            h.opcode < RATEV_OPCODES &&
            (h.phase == IN_OS || h.phase == NOTIFYING || h.phase == FREED) &&
            h.len <= RATEV_MAX_DATA &&
            h.msg == OPCODES[h.opcode].head &&
            h.len + h.msg <= RATEV_MAX_DATA &&
            gathers_len(h.opcode, h.len) &&
            h.lent <= lc &&
            (h.lent != 0 ==> h.msg == 0) &&
            (h.lent == 0 ==> block(h.bytes, h.class) && held_size(h) <= \block_length(h.bytes) &&
                buf_in(h.bytes, \block_length(h.bytes), d, hb, hc, lb, lc)) &&
            buf_in(h.bytes, held_size(h), d, hb, hc, lb, lc);

    // Lent entry: UNLENT and linked to an entry or none, or lent under a serial in
    // 1 ..= LENT_SERIALS with its bytes.
    predicate lent_val(struct lent l, struct shared *d, struct held *hb, integer hc, struct lent *lb, integer lc) =
        (l.phase == UNLENT || l.phase == LENT || l.phase == HELD || l.phase == SENDING) &&
        (l.phase == UNLENT ==> l.next == LENT_NONE || l.next < lc) &&
        (l.phase != UNLENT ==>
            1 <= l.serial <= LENT_SERIALS && l.size <= RATEV_MAX_DATA && block(l.bytes, l.class) &&
            l.size <= \block_length(l.bytes) && buf_in(l.bytes, l.size, d, hb, hc, lb, lc) &&
            buf_in(l.bytes, \block_length(l.bytes), d, hb, hc, lb, lc));

    predicate buf_ok(struct shared *d, uint8_t *p, integer n) =
        buf_in(p, n, d, d->held, d->held_cap, d->lent, d->lent_cap);

    predicate holds(struct shared *d, uint64_t user) =
        (uint32_t)user < d->held_cap && d->held[(uint32_t)user].bytes != \null && d->held[(uint32_t)user].user == user;

    // SHARED_OK's part with no quantifier.
    predicate shape(struct shared *d) =
        \valid(d) &&
        d->held_cap <= 2 * RATEV_MAX_HELD && d->lent_cap <= RATEV_MAX_HELD &&
        \valid(d->held + (0 .. d->held_cap - 1)) && \valid(d->lent + (0 .. d->lent_cap - 1)) &&
        \separated(d, d->held + (0 .. d->held_cap - 1), d->lent + (0 .. d->lent_cap - 1)) &&
        \base_addr(d) != \base_addr(d->held) && \base_addr(d) != \base_addr(d->lent) &&
        (d->held_cap > 0 && d->lent_cap > 0 ==> \base_addr(d->held) != \base_addr(d->lent)) &&
        d->slot < DRIVERS && d->lent_serial <= LENT_SERIALS &&
        (d->lent_free == LENT_NONE || d->lent_free < d->lent_cap);

    // Spare buffer j, of class k: a whole block of that class, the driver's to write.
    predicate spare_val(uint8_t *p, integer k, struct shared *d, struct held *hb, integer hc, struct lent *lb, integer lc) =
        block(p, k) && buf_in(p, \block_length(p), d, hb, hc, lb, lc);
*/
// What every function of common.c keeps true of a driver: its shape, each entry, and the links
// between them. A macro, so each part is a hypothesis of its own, with no definition to unfold.
#define SHARED_OK(d) (shape(d) && (\forall integer i_; 0 <= i_ < (d)->held_cap ==> held_ok(d, i_)) && \
                      (\forall integer i_; 0 <= i_ < (d)->lent_cap ==> lent_ok(d, i_)) && \
                      (\forall integer i_; 0 <= i_ < (d)->held_cap ==> lent_linked(d, i_)) && \
                      (\forall integer i_; 0 <= i_ < (d)->lent_cap ==> held_linked(d, i_)) && \
                      free_head(d) && \
                      (\forall integer k_; 0 <= k_ < CLASSES ==> (d)->spares[k_] <= SPARES) && \
                      (\forall integer k_, j_; 0 <= k_ < CLASSES && k_ * SPARES <= j_ < k_ * SPARES + (d)->spares[k_] ==> spare_ok(d, k_, j_)))
/*@

    // Caller memory of `n` bytes at `p`: none of the driver's struct or tables.
    predicate theirs(struct shared *d, uint8_t *p, integer n) =
        \separated(p + (0 .. n - 1), d) &&
        \separated(p + (0 .. n - 1), d->held + (0 .. d->held_cap - 1)) &&
        \separated(p + (0 .. n - 1), d->lent + (0 .. d->lent_cap - 1));
*/

// Take and release `table_lock`, the process-wide lock over the handle table and the fd
// bitmap.
void lock_table(void);
void unlock_table(void);

// Whether `fd` belongs to a live driver: for certain under `table_lock` or between begin_close and
// end_close.
int any_driver_fd(int fd);

// Under `table_lock`: marks an fd the backend keeps for the whole process, not one driver's
// (IOCP's shared completion port and AFD device), so CLOSE and ratev_close refuse it for
// good. At most two.
void keep_driver_fd(int fd);

// axiom: a driver for this handle owned by the calling thread, or NULL.
struct shared *owned(int64_t handle);

// The held slot of the op with data under exactly `user`, or NULL.
/*@ requires SHARED_OK(d);
    assigns \nothing;
    ensures holds(d, user) ? \result == &d->held[(uint32_t)user] : \result == \null;
*/
struct held *held_of(struct shared *d, uint64_t user);

// What reaped does to an op's held slot, for a backend that has it at hand.
/*@ requires \valid(held);
    assigns held->phase, held->result, held->flags;
    ensures held->phase == FREED && held->result == result && held->flags == flags;
*/
static inline void let_go(struct held *held, int32_t result, uint32_t flags) {
    held->phase = FREED;
    held->result = result;
    held->flags = flags;
}

// Records that the completion of the op with data under `user` was reaped with `result`
// and, for an op that reports them, `flags` (RATEV_MSG_TRUNC),
// so take may free its bytes. Backends call it only for that op's own completion. Gives
// its held slot, or NULL if none holds `user`.
/*@ requires SHARED_OK(d);
    assigns d->held[(uint32_t)user].phase, d->held[(uint32_t)user].result, d->held[(uint32_t)user].flags;
    ensures SHARED_OK(d);
    ensures holds(d, user) ? \result == &d->held[(uint32_t)user] : \result == \null;
    ensures holds(d, user) ==> \result->phase == FREED && \result->result == result;
    ensures holds(d, user) ==> \result->flags == flags || \result->flags == (flags | RATEV_MSG_COPIED);
*/
struct held *reaped(struct shared *d, uint64_t user, int32_t result, uint32_t flags);

// The native error `e` (errno), as -RATEV_E* (posix.c).
int error_of(int e);

// ---- Each backend defines these. -------------------------------------------------------

// Whether the OS's sockets are ready to use: [iocp] Winsock started; elsewhere always.
int sockets_ready(void);
// Whether the backend's SEND_ZC always copies (kqueue, iocp: it is SEND), so reaped flags
// every one RATEV_MSG_COPIED. [uring]: 0; reap flags those it sent again as a SEND.
extern const int ZC_COPIES;

// Under `table_lock`: a new driver for at least `entries` queued ops with its fds in
// fds[], zeroed but for its own fields, or NULL with -RATEV_E* in *err.
struct shared *backend_open(uint32_t entries, int *err);
// Under `table_lock`: closes the driver's fds and frees it. common.c has already freed the
// spare buffers and the held table, not the held bytes (CONTRACT.md §11).
void backend_close(struct shared *d);
// Under `table_lock`: ends the owner's current or next wait. 0 or -RATEV_E*.
int backend_notify(struct shared *d);
// Whether `op`, checked by push, fits: 0, -RATEV_EBUSY (queue full) or -RATEV_ENOMEM.
// Changes nothing a binding can see.
int backend_room(struct shared *d, const struct ratev_op *op);
// Queues `op`, which push has checked and backend_room made room for. `held` is its slot,
// with the bytes, or NULL for an op without data.
void backend_queue(struct shared *d, const struct ratev_op *op, struct held *held);
// ratev_driver_wait_min and ratev_driver_reap, on the caller's own driver.
int backend_wait(struct shared *d, uint32_t min_complete, uint32_t min_usec, int64_t max_ns);
int backend_reap(struct shared *d, struct ratev_done *out, size_t cap);

#endif
