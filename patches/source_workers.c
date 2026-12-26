// Source engine (Half-Life 2 with its episodes and Lost Coast, Portal,
// Counter-Strike: Source, Team Fortress 2): no pause when the worker threads are stopped.
//
// Before a game is saved or a map is loaded, the main thread has its workers stop
// (CThreadPool::SuspendExecution): it leaves each a message and waits for the answers. But a
// worker without work waits up to 100 ms for new work, and only then looks for messages. Here
// the event that new work sets is set as well, so that all look at once.
#include "../src/patches.h"
#include <string.h>

#define U32(a) (*(uint32_t *)G2H(a))

// CJobQueue: +0xc how many jobs wait, +0x54 the event, set as long as there are any
enum { JOBS = 0xc, EVENT = 0x54 };
static g32 wait_for_reply, set, reset;
static uint32_t queue_of;		// where a worker has the queue that all share

static int jobs(g32 queue) { return __atomic_load_n((int *)G2H(queue + JOBS), __ATOMIC_SEQ_CST) != 0; }

// CWorkerThread::WaitForReply(this, how long)
static void t_wait(uint32_t *args, struct hres *r)
{
	const g32 queue = U32(A(0) + queue_of);
	gcall(set, 1, queue + EVENT);
	RET(gcall(wait_for_reply, 2, A(0), A(1)));
	// As the queue would have it again. Other threads may add and take jobs meanwhile, and
	// each sets the event after it has changed the number: so look at the number again.
	int some;
	do {
		some = jobs(queue);
		gcall(some ? set : reset, 1, queue + EVENT);
	} while (jobs(queue) != some);
}
static struct hfn h_wait = R("CWorkerThread::WaitForReply (mac32 patch)", t_wait);

static int apply(struct image *img)
{
	// movl queue_of(%esi), %eax; addl $0x54, %eax; movl %eax, (%esp); movl $100, 4(%esp)
	static const uint8_t load[] = { 0x8b, 0x86 }, wait[] = { 0x83, 0xc0, EVENT, 0x89, 0x04, 0x24, 0xc7, 0x44, 0x24, 0x04, 100, 0, 0, 0 };
	// movl $-1, 4(%esp); call WaitForReply
	static const uint8_t reply[] = { 0xc7, 0x44, 0x24, 0x04, 0xff, 0xff, 0xff, 0xff, 0xe8 };
	const g32 run = macho_local_sym(img, "__ZN10CJobThread3RunEv"), suspend = macho_local_sym(img, "__ZN11CThreadPool16SuspendExecutionEv");
	if (!run || !suspend) return 0;
	const uint8_t *at = memmem(G2H(run), 0x100, wait, sizeof wait);
	uint8_t *call = memmem(G2H(suspend), 0x100, reply, sizeof reply);
	if (!at || memcmp(at - 6, load, sizeof load) || !call) return 0;
	memcpy(&queue_of, at - 4, 4);
	set = macho_find_any("__ZN12CThreadEvent3SetEv");
	reset = macho_find_any("__ZN12CThreadEvent5ResetEv");
	wait_for_reply = macho_find_any("__ZN13CWorkerThread12WaitForReplyEj");
	if (!set || !reset || !wait_for_reply) return 0;
	call += sizeof reply;
	const g32 rel = hfn_stub(&h_wait) - ((g32)(uintptr_t)call + 4);
	memcpy(call, &rel, 4);
	return 1;
}

#define WORKERS(name, hash, title) \
	const struct guest_patch name = { .library = "libvstdlib.dylib", .sha256 = hash, .game = title, \
		.what = "saving and loading do not wait for idle threads", .apply = apply }
WORKERS(patch_hl2_workers, "0305b99d8d3ce20b47aa07356cced03c3e9383be9b20b06cd474c75a7e2a079f", "Half-Life 2, Portal (Nov 2024 builds)");
WORKERS(patch_css2017_workers, "e487859f5a5444d8c3eaafeec745dc4fb51aed22d94d5213710e73c7433f9d69", "Counter-Strike: Source (2017 build)");
WORKERS(patch_tf2_workers, "af644f758c10bcd8dd49d46df931cb0792e223b0f5c3b3a0031cf7cf01910f78", "Team Fortress 2 (Jan 2024 build)");
