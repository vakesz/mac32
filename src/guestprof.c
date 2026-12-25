// Optional sampling profile of the main thread's guest code. `sample` cannot
// name 32-bit frames under Rosetta, so MAC32_GUEST_PROFILE=<file> interrupts the
// main thread (with MAC32_GUEST_PROFILE_DRAWING=1: the thread that shows the frames)
// and writes "time ip function+offset bytes | callers" lines, one per
// sample. The callers come from the frame pointers, which the games' code keeps.
// Lines that start with # count the calls to the host since the last such lines.
#include "thunks.h"
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { RING = 1 << 14, DEPTH = 40, WORDS = 24 };
static struct { double t; uint64_t ip; const char *call; g32 from; g32 callers[DEPTH], stack[WORDS]; } ring[RING];
static g32 stack_low, stack_high;
static volatile uint32_t head;
static pthread_t target;
static FILE *out;
static const char *volatile current;	// host work in progress on the main thread
int guestprof_on;
static uint32_t *volatile call_args;	// its arguments, on the guest's stack

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

const char *guestprof_note(const char *call)
{
	if (!pthread_equal(pthread_self(), target)) return NULL;
	const char *was = current;
	current = call;
	return was;
}

// a frame was shown: is this the thread to follow?
void guestprof_frame(void)
{
	static int drawing = -1;
	if (drawing < 0) drawing = getenv("MAC32_GUEST_PROFILE_DRAWING") != NULL;
	if (drawing && !pthread_equal(pthread_self(), target)) target = pthread_self(), stack_high = 0;
}

static struct { const char *name; uint32_t now, told; } counts[8192];	// by stub number
void guestprof_from(uint32_t *args, uint32_t idx, const char *name)
{
	if (!pthread_equal(pthread_self(), target)) return;
	if (idx < sizeof counts / sizeof *counts) counts[idx].name = name, counts[idx].now++;
	call_args = args;
	if (!stack_high) cpu_guest_stack_bounds(&stack_low, &stack_high);
}

static void hit(int sig, siginfo_t *si, void *ucv)
{
	(void)sig; (void)si;
	const __auto_type regs = &((ucontext_t *)ucv)->uc_mcontext->__ss;
	uint32_t *args = call_args;
	const int host = regs->__rip >= 0x100000000ull;
	uint32_t i = head;
	ring[i % RING].t = now();
	ring[i % RING].ip = regs->__rip;
	ring[i % RING].call = current;
	ring[i % RING].from = host && args ? args[-1] : 0;		// see _t_hostcall32 for what is in front of them
	const g32 sp = (g32)regs->__rsp;
	const int own = !host && sp >= stack_low && sp < stack_high - 4 * WORDS && !(sp & 3);
	for (int k = 0; k < WORDS; k++) ring[i % RING].stack[k] = own ? ((uint32_t *)G2H(sp))[k] : 0;
	g32 frame = host ? args ? args[-3] : 0 : (g32)regs->__rbp;
	for (int k = 0; k < DEPTH; k++) {
		const int good = frame >= stack_low && frame < stack_high && !(frame & 3);
		ring[i % RING].callers[k] = good ? ((uint32_t *)G2H(frame))[1] : 0;
		if (!good) break;
		const g32 next = *(uint32_t *)G2H(frame);
		frame = next > frame ? next : 0;
	}
	__sync_synchronize();
	head = i + 1;
}

static void *drive(void *arg)
{
	(void)arg;
	uint32_t tail = 0;
	sleep(10);	// signals during startup can interrupt the Steam connection
	for (unsigned tick = 1;; tick++) {
		usleep(1000);
		pthread_kill(target, SIGPROF);
		if (tick % 256) continue;
		for (uint32_t end = head; tail != end; tail++) {
			uint64_t ip = ring[tail % RING].ip;
			g32 off = 0;
			const char *name = ip < 0x100000000ull ? macho_addr_name((g32)ip, &off) : "host";
			int small = 0;		// guest/fastlibc.c keeps no frame pointers
			if (!name) name = fastlibc_name((g32)ip, &off), small = 1;
			fprintf(out, "%.6f %llx %s+%x ", ring[tail % RING].t, (unsigned long long)ip, name ? name : "stub", off);
			if (ip >= 0x100000000ull) {
				fprintf(out, "%s", ring[tail % RING].call ? ring[tail % RING].call : "-");
				name = macho_addr_name(ring[tail % RING].from, &off);
				fprintf(out, " <%s+%x", name ? name : "?", off);
			}
			if (name && ip < 0x100000000ull)
				for (int i = 0; i < 8; i++) fprintf(out, "%02x", ((uint8_t *)G2H((g32)ip))[i]);
			fputs(" |", out);
			for (int k = 0; small && k < WORDS; k++) {
				const g32 a = ring[tail % RING].stack[k];
				g32 o = 0;
				const char *from = a > 0x1000 ? macho_addr_name(a, &o) : NULL;
				if (!from || o < 5 || ((uint8_t *)G2H(a))[-5] != 0xe8) continue;
				fprintf(out, " %s", from);
				break;
			}
			for (int k = 0; k < DEPTH && ring[tail % RING].callers[k]; k++)
				if ((name = macho_addr_name(ring[tail % RING].callers[k], &off))) fprintf(out, " %s", name);
			fputc('\n', out);
		}
		for (unsigned i = 0; i < sizeof counts / sizeof *counts; i++) {
			const uint32_t n = counts[i].now;
			if (n != counts[i].told) fprintf(out, "# %.3f %u %s\n", now(), n - counts[i].told, counts[i].name);
			counts[i].told = n;
		}
		fflush(out);
	}
	return NULL;
}

// call on the main thread, after its alternate signal stack exists
void guestprof_start(void)
{
	const char *path = getenv("MAC32_GUEST_PROFILE");
	if (!path || !(out = fopen(path, "w"))) return;
	target = pthread_self();
	struct sigaction sa = { .sa_sigaction = hit, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART };
	sigaction(SIGPROF, &sa, NULL);
	guestprof_on = 1;
	pthread_t t;
	pthread_create(&t, NULL, drive, NULL);
	pthread_detach(t);
}
