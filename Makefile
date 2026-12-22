# libratev with GNU make and a C11 compiler.
#
#   make                  build/libratev.a and build/libratev.so (.dll on Windows)
#   make install          ratev.h, ratev_deque.h, both libraries and libratev.pc under PREFIX (/usr/local)
#   make examples         the four echo examples, one per async discipline (examples/), not on Windows
#   make test             run driver_test, deque_test, and the examples under examples/smoke.c
#   make fuzz             build driver_fuzz (clang) and run it for FUZZ_TIME seconds
#   make prove            check common.c's, socket.c's and deque.c's contracts with Frama-C/WP (docs/DRIVER_PROOFS.md)
#   make prove-vacuity    check that no proved function's requires is contradictory
#   make mutants          check that each mutant of proof/mutants.tsv fails its proof
#   (the three in the framac/frama-c:33.0 image: proof/box.sh make prove prove-vacuity mutants)
#   make eva              run Frama-C/Eva over the files with no kernel ring (proof/eva.c)
#   make scope            run every sequence of calls in a tiny scope over common.c, and its mutants
#   make sim              explore uring.c against a simulated io_uring, and its mutants (proof/sim)
#   make sim-names        the same, checking that states the explorer takes for one behave as one
#   make sim-real         check the simulated kernel's table against this machine's
#   make genmc            model-check the lock-free code with GenMC, and its mutants
#   make clean
#
# Sanitizers: make test OUT=build/san CFLAGS='-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all'
# Or with no make at all, on Linux:
#   cc -std=c11 -O2 -fPIC -c uring.c epoll.c common.c socket.c posix.c version.c deque.c && ar rcs libratev.a *.o
#
# The backend is chosen by OS: uring.c on Linux, kqueue.c on macOS and the BSDs, iocp.c on
# Windows (MSYS2's CLANG64 or MINGW64: clang or gcc with mingw-w64). common.c and socket.c
# are every backend's, posix.c every one's but IOCP's. deque.c, the work-stealing deque
# (docs/DEQUE.md), needs none of them: it is in the library for one file to link, and a
# static link leaves it out unless it is called.

UNAME := $(shell uname -s)
BACKEND_Linux := uring.c epoll.c
BACKEND_Darwin := kqueue.c
BACKEND_FreeBSD := kqueue.c
BACKEND_OpenBSD := kqueue.c
BACKEND_NetBSD := kqueue.c
# Windows under MSYS2 or MinGW: uname says MINGW64_NT-..., MSYS_NT-...
BACKEND := $(if $(findstring _NT,$(UNAME)),iocp.c,$(BACKEND_$(UNAME)))
ifeq ($(wildcard $(BACKEND)),)
$(error no libratev backend for $(UNAME) yet: $(or $(BACKEND),none) is not written (docs/CONTRACT.md, "Writing a backend"))
endif

CC ?= cc
FUZZ_CC ?= clang
CFLAGS ?= -O2 -g
WARN := -std=c11 -Wall -Wextra -Werror
OUT ?= build
FUZZ_TIME ?= 60
WINDOWS := $(findstring iocp,$(BACKEND))
# clang has no libFuzzer for mingw-w64: there fuzz_main.c feeds random inputs instead.
FUZZ_SAN := $(if $(WINDOWS),address,fuzzer,address),undefined
FUZZ_MAIN := $(if $(WINDOWS),fuzz_main.c)
FUZZ_ARGS := $(if $(WINDOWS),$(FUZZ_TIME),-max_total_time=$(FUZZ_TIME) -rss_limit_mb=4096 $(OUT)/corpus)
SRCS := $(BACKEND) common.c socket.c $(if $(WINDOWS),,posix.c) version.c deque.c
OBJS := $(SRCS:%.c=$(OUT)/%.o)
# Windows code is always position-independent, and its libraries are named apart.
PIC := $(if $(WINDOWS),,-fPIC)
SO := $(if $(WINDOWS),dll,so)
LIBS := $(if $(WINDOWS),-lws2_32 -lntdll)
# The examples are POSIX (fork, ucontext, a non-blocking recv): none on Windows.
EXAMPLES := state_machine callbacks coroutines readiness smoke
EXAMPLE_BINS := $(if $(WINDOWS),,$(EXAMPLES:%=$(OUT)/examples/%))

all: $(OUT)/libratev.a $(OUT)/libratev.$(SO)

$(OUT)/%.o: %.c ratev.h common.h closes.h ratev_deque.h | $(OUT)
	$(CC) $(WARN) $(CFLAGS) $(PIC) -c $< -o $@

$(OUT)/libratev.a: $(OBJS)
	$(AR) rcs $@ $^

$(OUT)/libratev.$(SO): $(OBJS)
	$(CC) $(CFLAGS) -shared -pthread $^ $(LIBS) -o $@

# From the sources, with the test-only hooks (RATEV_TEST_HOOKS: iocp.c's fault injection).
$(OUT)/driver_test: driver_test.c test_os.h $(SRCS) ratev.h common.h closes.h | $(OUT)
	$(CC) $(WARN) $(CFLAGS) -DRATEV_TEST_HOOKS -pthread driver_test.c $(SRCS) $(LIBS) -o $@

# deque.c alone: it needs nothing of the driver.
$(OUT)/deque_test: deque_test.c deque.c ratev_deque.h | $(OUT)
	$(CC) $(WARN) $(CFLAGS) -pthread deque_test.c deque.c -o $@

# Twice: with the io_uring features the kernel has, and with all off, so each fallback runs too.
# Then the deque's, and each example serves the smoke test's connections (examples/smoke.c).
test: $(OUT)/driver_test $(OUT)/deque_test $(EXAMPLE_BINS)
	$(OUT)/driver_test
	RATEV_URING_OFF=msg_ring $(OUT)/driver_test
	$(OUT)/deque_test
	$(if $(EXAMPLE_BINS),$(OUT)/examples/smoke $(filter-out %/smoke,$(EXAMPLE_BINS)))

examples: $(EXAMPLE_BINS)

$(OUT)/examples/%: examples/%.c examples/echo.h $(OUT)/libratev.a
	@mkdir -p $(@D)
	$(CC) $(WARN) $(CFLAGS) -I. $< $(OUT)/libratev.a -pthread $(LIBS) -o $@

# pkg-config's version is the header's.
VERSION := $(shell sed -n 's/^\#define RATEV_DRIVER_VERSION_MAJOR //p' ratev.h).$(shell sed -n 's/^\#define RATEV_DRIVER_VERSION_MINOR //p' ratev.h)
PREFIX ?= /usr/local
LIBDIR ?= $(PREFIX)/lib
INCLUDEDIR ?= $(PREFIX)/include
install: all
	install -d $(DESTDIR)$(INCLUDEDIR) $(DESTDIR)$(LIBDIR)/pkgconfig
	install -m 644 ratev.h $(DESTDIR)$(INCLUDEDIR)/ratev.h
	install -m 644 ratev_deque.h $(DESTDIR)$(INCLUDEDIR)/ratev_deque.h
	install -m 644 $(OUT)/libratev.a $(DESTDIR)$(LIBDIR)/libratev.a
	install -m 755 $(OUT)/libratev.$(SO) $(DESTDIR)$(LIBDIR)/libratev.$(SO)
	sed -e 's|@LIBDIR@|$(LIBDIR)|' -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|' -e 's|@VERSION@|$(VERSION)|' \
		-e 's|@LIBS@|$(LIBS)|' libratev.pc.in > $(DESTDIR)$(LIBDIR)/pkgconfig/libratev.pc

# libFuzzer needs clang. Leak checks are off: close leaks in-flight ops' data by design.
$(OUT)/driver_fuzz: driver_fuzz.c test_os.h $(FUZZ_MAIN) $(SRCS) ratev.h common.h closes.h | $(OUT)
	$(FUZZ_CC) -std=c11 -g -O1 -fsanitize=$(FUZZ_SAN) -fno-sanitize-recover=all -pthread \
		driver_fuzz.c $(FUZZ_MAIN) $(SRCS) $(LIBS) -o $@

fuzz: $(OUT)/driver_fuzz
	mkdir -p $(OUT)/corpus
	ASAN_OPTIONS=detect_leaks=0 $(OUT)/driver_fuzz $(FUZZ_ARGS)

# Frama-C 33 with Alt-Ergo 2.6, as in the framac/frama-c:33.0 image CI runs. Alt-Ergo only: Z3
# under Why3 1.8 proves false goals (docs/ISSUES.md, "Proof tool issues"). Every goal must be
# proved: the run fails on any timeout or unknown. No cache, so a proof is redone, never
# remembered. PROVE_FCT is each function whose contract WP checks; the rest of common.c is
# trusted (docs/DRIVER_PROOFS.md names each part and why).
PROVE_FCT := class_of any_driver_fd keep_driver_fd mark_driver_fds self owned driver_fd held_of lent_of arrived \
	release let_go reaped ratev_driver_notify ratev_buf_bytes ratev_driver_take ratev_driver_take_msg take_held pooled unpool \
	unlend ratev_buf_free lend lend_out ratev_driver_take_buf ratev_driver_take_buf_msg free_returns shut destroy ratev_driver_close \
	check_opcode check_user check_len check_path check_flags push hold send_by give_back vacate gather push_pieces \
	ratev_driver_wait_min ratev_driver_wait ratev_driver_reap ratev_driver_poll write_info ratev_driver_info
# These move structs in and out of bytes, which WP's Typed model refuses: they are proved in its
# Bytes model, on the same contracts.
PROVE_BYTES_FCT := check_addr fill write_msg entry_at piece_at write_piece
# These have goals Alt-Ergo proves only split, one per path and conjunct (-wp-split).
PROVE_SPLIT_FCT := enqueue enqueue_pieces free_lent ratev_buf_alloc take_buf_held drain_closed
# socket.c's moves between ratev_addr and ratev_dgram and the OS's sockaddrs and control messages,
# in the Bytes model, over glibc's layouts (proof/include); __cmsg_nxthdr is glibc's, copied there.
PROVE_SOCKET_FCT := to_sockaddr from_sockaddr add_control to_control from_control rights __cmsg_nxthdr
# deque.c's sequential contracts (its threads are GenMC's), and proof/deque_seq.c's use of them
# together: a pushed id comes back from pop and from steal.
PROVE_DEQUE_FCT := ratev_deque_init ratev_deque_push ratev_deque_pop ratev_deque_steal ratev_deque_len
PROVE_DEQUE_SEQ_FCT := round_trip
comma := ,
list = $(subst $(eval) ,$(comma),$(strip $(1)))
# -wp-alias-vars=table keeps the handle table in WP's heap. Kept as a plain logic value, as WP
# does for a global whose address C never takes, the drivers it points to were given a region
# that made any live driver contradictory, and every contract over one held vacuously
# (docs/DRIVER_PROOFS.md, "Mutants WP rejects").
PROVE_TIMEOUT ?= 120
PROVE_PAR ?= 6
FRAMA_C := frama-c -machdep ./proof/machdep.yaml -cpp-extra-args=-std=c11 -wp -wp-rte -wp-init-const -wp-alias-vars=table \
	-wp-prover alt-ergo -wp-timeout $(PROVE_TIMEOUT) -wp-par $(PROVE_PAR) -wp-memlimit 1500 -wp-cache none \
	-cpp-frama-c-compliant
# Frama-C's preprocessor: proof/include ahead of Frama-C's libc, for the headers socket.c needs that
# it lacks or lays out unlike glibc. In CPP, which Frama-C reads, as vacuity.sh splits the command.
prove prove-vacuity mutants eva: export CPP := gcc -C -E -I. -Iproof/include
# Each run with functions: name:functions. Its WP options by name, in PROVE_Name. The lemmas,
# which -wp-fct leaves out, are a run of their own with no functions (PROVE_LEMMAS= drops it).
PROVE_LEMMAS ?= Lemma:
PROVE_RUNS = $(foreach r,Typed Bytes Split Socket Deque DequeSeq,$(if $(strip $(PROVE_$(r)_FCT)),$(r):$(call list,$(PROVE_$(r)_FCT)))) $(PROVE_LEMMAS)
PROVE_Typed_FCT = $(PROVE_FCT)
PROVE_Bytes_FCT = $(PROVE_BYTES_FCT)
PROVE_Split_FCT = $(PROVE_SPLIT_FCT)
PROVE_Socket_FCT = $(PROVE_SOCKET_FCT)
PROVE_Deque_FCT = $(PROVE_DEQUE_FCT)
PROVE_DequeSeq_FCT = $(PROVE_DEQUE_SEQ_FCT)
PROVE_Typed := -wp-model Typed
PROVE_Bytes := -wp-model Bytes
PROVE_Split := -wp-model Typed -wp-split
PROVE_Socket := -wp-model Bytes
PROVE_Deque := -wp-model Typed
PROVE_DequeSeq := -wp-model Typed
PROVE_Lemma := -wp-model Typed -wp-prop=@lemma

# First the arithmetic the socket.c proofs take as given, against this libc (proof/cmsg_align.c).
prove: | $(OUT)
	$(CC) -O2 proof/cmsg_align.c -o $(OUT)/cmsg_align && $(OUT)/cmsg_align
	test -n "$(PROVE_RUNS)" || exit 1; rm -f $(OUT)/prove-*.log; status=0; \
	for run in $(PROVE_RUNS); do \
		log=$(OUT)/prove-$${run%%:*}.log; \
		f=common.c; case $$run in Typed:*) o='$(PROVE_Typed)';; Bytes:*) o='$(PROVE_Bytes)';; Split:*) o='$(PROVE_Split)';; \
			Socket:*) o='$(PROVE_Socket)'; f=socket.c;; Lemma:*) o='$(PROVE_Lemma)';; \
			Deque:*) o='$(PROVE_Deque)'; f=deque.c;; DequeSeq:*) o='$(PROVE_DequeSeq)'; f=proof/deque_seq.c;; esac; \
		fct=$${run#*:}; $(FRAMA_C) $$o $$f $${fct:+-wp-fct $$fct} > $$log 2>&1 || status=1; \
		grep -E '^\[wp\] \[(Timeout|Unknown|Failure|Unsuccess)|Proved goals|^\[kernel\].*[Ee]rror' $$log; \
		grep -Eq 'Proved goals: +([0-9]+) / \1$$' $$log || status=1; \
	done; test $$status = 0

# Each proved function's requires must be satisfiable: WP must fail to prove `assert \false`
# first in its body (proof/vacuity.sh).
prove-vacuity: | $(OUT)
	for run in $(filter-out Lemma:,$(PROVE_RUNS)); do \
		f=common.c; case $$run in Typed:*) o='$(PROVE_Typed)';; Bytes:*) o='$(PROVE_Bytes)';; Split:*) o='$(PROVE_Split)';; \
			Socket:*) o='$(PROVE_Socket)'; f=socket.c;; \
			Deque:*) o='$(PROVE_Deque)'; f=deque.c;; DequeSeq:*) o='$(PROVE_DequeSeq)'; f=proof/deque_seq.c;; esac; \
		proof/vacuity.sh $(OUT)/$${run%%:*} $$f $(FRAMA_C) $$o -- $$(echo $${run#*:} | tr , ' ') || exit 1; \
	done

# Each row of proof/mutants.tsv is a change to common.c, socket.c or a proof header that `make prove`
# of its function must reject (or, a known hole, still prove), docs/DRIVER_PROOFS.md "Mutants".
# MUTANTS_PAR at once.
MUTANTS_PAR ?= 3
mutants: | $(OUT)
	proof/mutants.sh $(OUT)/mutants proof/mutants.tsv $(MUTANTS_PAR) PROVE_TIMEOUT=$(PROVE_TIMEOUT) PROVE_PAR=$(PROVE_PAR)

# Eva over the driver's files that need no kernel ring, as proof/eva.c's closed program
# (docs/DRIVER_PROOFS.md, "Stage 5"). Its alarms are explained there, not zero: it fails when
# their count is not EVA_ALARMS, so a new one is triaged before it is let in.
EVA_ALARMS := 747
eva: | $(OUT)
	frama-c -machdep ./proof/machdep.yaml -cpp-extra-args=-std=c11 -cpp-frama-c-compliant \
		common.c socket.c posix.c version.c proof/eva.c -eva -main main -then -metrics -metrics-eva-cover > $(OUT)/eva.log 2>&1
	sed -n '/ANALYSIS SUMMARY/,/have been proven/p' $(OUT)/eva.log
	grep -Eq '^  $(EVA_ALARMS) alarms generated' $(OUT)/eva.log || { echo "eva: not $(EVA_ALARMS) alarms: triage the change"; exit 1; }

# Every sequence of calls in a tiny scope over the real common.c, with one owner checked for each
# block after every call (proof/scope.c): each of SCOPES to its end, then shallower under ASan and
# UBSan, then the mutants it must catch.
scope: | $(OUT)
	proof/scope.sh $(OUT) run
	CC=$(FUZZ_CC) proof/scope.sh $(OUT) san
	CC=$(FUZZ_CC) proof/scope.sh $(OUT) mutants

# The real uring.c, common.c and posix.c over a simulated kernel (docs/DRIVER_PROOFS.md, "The
# simulated kernel"): every sequence of calls and of the kernel's choices up to each scenario's bounds,
# then each row of proof/sim/mutants.tsv must fail. SIM_PAR at once, each up to 500 MB.
SIM_PAR ?= 4
sim:
	proof/sim/check.sh run $(OUT)/sim $(SIM_PAR)
	proof/sim/check.sh mutants $(OUT)/sim $(SIM_PAR)

sim-names:
	proof/sim/check.sh run $(OUT)/sim $(SIM_PAR) -c

# Real sockets, pipes and files, on a kernel with every feature uring.c takes (6.18).
sim-real: | $(OUT)
	$(CC) -std=gnu11 -O2 -Wall -Wextra proof/sim/real.c -o $(OUT)/sim-real
	$(OUT)/sim-real

# GenMC v0.20.0 (docs/DRIVER_PROOFS.md, "Concurrency"): every RC11 execution of small harnesses
# over the real common.c and uring.c, and a model of iocp.c's router; then each harness's
# mutants must fail.
GENMC ?= genmc
genmc:
	GENMC=$(GENMC) sh proof/genmc/check.sh

$(OUT):
	mkdir -p $@

clean:
	rm -rf $(OUT)

.PHONY: all install examples test fuzz prove prove-vacuity mutants eva scope sim sim-names sim-real genmc clean
