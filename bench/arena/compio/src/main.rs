//! The arena's server on compio-driver, the driver under compio, by itself: push an op, poll the
//! proactor, pop the ops whose wakers it woke. A waker here is its connection's address, and waking it puts
//! that on the thread's list, so nothing is allocated per op beyond what the driver does.
use compio_buf::{BufResult, IntoInner, IoBuf, IoBufMut, SetLen};
use compio_driver::op::{Accept, Recv, RecvFlags, Send, SendFlags};
use compio_driver::{Key, OpCode, Proactor, PushEntry};
use std::cell::RefCell;
use std::ffi::{c_char, c_int};
use std::mem::MaybeUninit;
use std::os::fd::{AsRawFd, BorrowedFd, FromRawFd, OwnedFd};
use std::task::{RawWaker, RawWakerVTable, Waker};

const CAP: usize = 16384;

/// app.h's struct bytes.
#[repr(C)]
struct Bytes {
    input: *mut u8,
    out: *mut u8,
    have: usize,
    src: *mut u8,
    off: usize,
    len: usize,
}

unsafe extern "C" {
    fn app_answer(app: c_int, b: *mut Bytes) -> c_int;
    fn app_listen(port: c_int, nonblocking: c_int) -> c_int;
    fn app_main(argc: c_int, argv: *const *const c_char, serve: extern "C" fn(c_int, c_int, *const c_char)) -> !;
}

/// Bytes of a connection's buffer, which outlives its op: the driver takes buffers by value.
struct Part(*mut u8, usize);

impl IoBuf for Part {
    fn as_init(&self) -> &[u8] {
        unsafe { std::slice::from_raw_parts(self.0, self.1) }
    }
}
impl SetLen for Part {
    unsafe fn set_len(&mut self, _: usize) {}
}
impl IoBufMut for Part {
    fn as_uninit(&mut self) -> &mut [MaybeUninit<u8>] {
        unsafe { std::slice::from_raw_parts_mut(self.0.cast(), self.1) }
    }
}

type Fd = BorrowedFd<'static>;

enum Op {
    None,
    Accept(Key<Accept<Fd>>),
    Recv(Key<Recv<Part, Fd>>),
    Send(Key<Send<Part, Fd>>),
}

struct Conn {
    b: Bytes,
    fd: OwnedFd,
    op: Op,
    bufs: [[u8; CAP]; 2],
}

thread_local! {
    static WOKEN: RefCell<Vec<*mut Conn>> = const { RefCell::new(Vec::new()) };
}

fn wake(c: *const ()) {
    WOKEN.with_borrow_mut(|w| w.push(c as *mut Conn));
}
static CONN_WAKER: RawWakerVTable = RawWakerVTable::new(|c| RawWaker::new(c, &CONN_WAKER), wake, wake, |_| {});

fn push<T: OpCode + 'static>(driver: &mut Proactor, c: *mut Conn, op: T) -> Key<T> {
    match driver.push(op) {
        PushEntry::Pending(key) => {
            driver.update_waker(&key, &unsafe { Waker::from_raw(RawWaker::new(c.cast(), &CONN_WAKER)) });
            key
        }
        PushEntry::Ready(_) => panic!("an op refused at once"),
    }
}

fn take<T: OpCode>(driver: &mut Proactor, key: Key<T>) -> std::io::Result<(usize, T)> {
    match driver.pop(key) {
        PushEntry::Ready(BufResult(r, op)) => r.map(|n| (n, op)),
        PushEntry::Pending(_) => panic!("woken without a result"),
    }
}

fn conn(fd: OwnedFd) -> *mut Conn {
    let c = Box::into_raw(Box::<Conn>::new_uninit()).cast::<Conn>();
    unsafe {
        let (input, out) = (&raw mut (*c).bufs[0], &raw mut (*c).bufs[1]);
        (&raw mut (*c).b).write(Bytes { input: input.cast(), out: out.cast(), have: 0, src: out.cast(), off: 0, len: 0 });
        (&raw mut (*c).fd).write(fd);
        (&raw mut (*c).op).write(Op::None);
    }
    c
}

/// Pushes what c does next: the SEND of what it has to answer, else a RECV.
unsafe fn next(driver: &mut Proactor, c: *mut Conn) {
    unsafe {
        let (b, fd) = (&(*c).b, BorrowedFd::borrow_raw((*c).fd.as_raw_fd()));
        (*c).op = if b.off < b.len {
            Op::Send(push(driver, c, Send::new(fd, Part(b.src.add(b.off), b.len - b.off), SendFlags::NOSIGNAL)))
        } else {
            Op::Recv(push(driver, c, Recv::new(fd, Part(b.input.add(b.have), CAP - b.have), RecvFlags::empty())))
        };
    }
}

extern "C" fn serve(port: c_int, app: c_int, _: *const c_char) {
    let mut driver = Proactor::builder()
        .capacity(4096)
        .single_issuer(true)
        .defer_taskrun(true)
        .build()
        .expect("proactor");
    let listener = conn(unsafe { OwnedFd::from_raw_fd(app_listen(port, 0)) });
    let accept = |driver: &mut Proactor| unsafe {
        let fd = BorrowedFd::borrow_raw((*listener).fd.as_raw_fd());
        (*listener).op = Op::Accept(push(driver, listener, Accept::new(fd)));
    };
    accept(&mut driver);
    let mut woken = Vec::new();
    loop {
        driver.poll(None).expect("poll");
        WOKEN.with_borrow_mut(|w| std::mem::swap(w, &mut woken));
        for c in woken.drain(..) {
            unsafe {
                let b = &mut (*c).b;
                let open = match std::mem::replace(&mut (*c).op, Op::None) {
                    Op::Accept(key) => {
                        // The op owns the socket it accepted.
                        if let Ok((_, op)) = take(&mut driver, key) {
                            next(&mut driver, conn(op.into_inner().0.into()));
                        }
                        accept(&mut driver);
                        continue;
                    }
                    Op::Recv(key) => {
                        let n = take(&mut driver, key).map_or(0, |(n, _)| n);
                        b.have += n;
                        n > 0 && app_answer(app, b) == 0
                    }
                    Op::Send(key) => take(&mut driver, key).map(|(n, _)| b.off += n).is_ok(),
                    Op::None => continue,
                };
                if open { next(&mut driver, c) } else { drop(Box::from_raw(c)) }
            }
        }
    }
}

fn main() {
    let args: Vec<_> = std::env::args().map(|a| std::ffi::CString::new(a).unwrap()).collect();
    let mut argv: Vec<_> = args.iter().map(|a| a.as_ptr()).collect();
    argv.push(std::ptr::null());
    unsafe { app_main(args.len() as c_int, argv.as_ptr(), serve) }
}
