// Copyright (c) 2008-2015 Travis Geiselbrecht
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

#pragma once

#include <arch/defines.h>
#include <arch/ops.h>
#include <arch/thread.h>
#include <arch/arch_ops.h>
#include <kernel/spinlock.h>
#include <kernel/wait.h>
#include <lk/compiler.h>
#include <lk/debug.h>
#include <lk/list.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/types.h>

__BEGIN_CDECLS

// debug-enable runtime checks
#if LK_DEBUGLEVEL > 1
#define THREAD_STATS 1
#define THREAD_STACK_HIGHWATER 1
#define THREAD_STACK_BOUNDS_CHECK 1
#ifndef THREAD_STACK_PADDING_SIZE
#define THREAD_STACK_PADDING_SIZE 256
#endif
#endif

enum thread_state {
    THREAD_SUSPENDED = 0,
    THREAD_READY,
    THREAD_RUNNING,
    THREAD_BLOCKED,
    THREAD_SLEEPING,
    THREAD_DEATH,
};

typedef int (*thread_start_routine)(void *arg);

// thread local storage
enum thread_tls_list {
#ifdef WITH_LIB_CONSOLE
    TLS_ENTRY_CONSOLE, // current console
#endif
#ifdef WITH_LIB_UTHREAD
    TLS_ENTRY_UTHREAD,
#endif
#ifdef WITH_LIB_LKUSER
    TLS_ENTRY_LKUSER,
#endif
    MAX_TLS_ENTRY
};

#define THREAD_FLAG_DETACHED                  (1<<0)
#define THREAD_FLAG_FREE_STACK                (1<<1)
#define THREAD_FLAG_FREE_STRUCT               (1<<2)
#define THREAD_FLAG_REAL_TIME                 (1<<3)
#define THREAD_FLAG_IDLE                      (1<<4)
#define THREAD_FLAG_DEBUG_STACK_BOUNDS_CHECK  (1<<5)

#define THREAD_MAGIC (0x74687264) // 'thrd'

#if THREAD_STATS
struct thread_specific_stats {
    lk_bigtime_t total_run_time;
    lk_bigtime_t last_run_timestamp;
    ulong schedules; // times this thread is scheduled to run.
};
#endif

typedef struct thread {
    uint32_t magic;
    struct list_node thread_list_node;

    // active bits
    struct list_node queue_node;
    int priority;
    enum thread_state state;
    int remaining_quantum;
    unsigned int flags;
#if WITH_SMP
    int curr_cpu;
    int pinned_cpu; // only run on pinned_cpu if >= 0
#endif
#if WITH_KERNEL_VM
    struct vmm_aspace *aspace;
#endif

    // if blocked, a pointer to the wait queue the thread is blocked on
    struct wait_queue *blocking_wait_queue;
    status_t wait_queue_block_ret;

    // architecture-specific thread state
    struct arch_thread arch;

    // kernel stack information
    void *stack;
    size_t stack_size;

    // thread entry point
    thread_start_routine entry;
    void *arg;

    // return code
    int retcode;
    struct wait_queue retcode_wait_queue;

    // thread local storage
    uintptr_t tls[MAX_TLS_ENTRY];

    // the C library's errno
    int libc_errno;

    char name[32];

#if THREAD_STATS
    struct thread_specific_stats stats;
#endif

    // THREAD_SIGNAL_* latched on the thread, only ever added; set under thread_lock
    _Atomic(uint32_t) signals;
    // blocked in a wait a signal may end (WAIT_QUEUE_INTERRUPTIBLE); under thread_lock
    bool interruptible;
} thread_t;

// Kill: the thread is to end at its next safe point. An interruptible wait
// (WAIT_QUEUE_INTERRUPTIBLE) returns ERR_INTERRUPTED and the code unwinds; on
// its way into or back to user mode the arch hands the thread to the
// user-space host's kill hook. Elsewhere the signal stays latched and nothing
// changes.
#define THREAD_SIGNAL_KILL (1u << 0)

// thread priority
#define NUM_PRIORITIES 32
#define LOWEST_PRIORITY 0
#define HIGHEST_PRIORITY (NUM_PRIORITIES - 1)
#define DPC_PRIORITY (NUM_PRIORITIES - 2)
#define IDLE_PRIORITY LOWEST_PRIORITY
#define LOW_PRIORITY (NUM_PRIORITIES / 4)
#define DEFAULT_PRIORITY (NUM_PRIORITIES / 2)
#define HIGH_PRIORITY ((NUM_PRIORITIES / 4) * 3)

// stack size
#ifdef CUSTOM_DEFAULT_STACK_SIZE
#define DEFAULT_STACK_SIZE CUSTOM_DEFAULT_STACK_SIZE
#else
#define DEFAULT_STACK_SIZE ARCH_DEFAULT_STACK_SIZE
#endif

// functions
void thread_become_idle(void) __NO_RETURN;
#if WITH_SMP
void thread_secondary_cpu_init_early(void);
void thread_secondary_cpu_entry(void) __NO_RETURN;
void thread_create_secondary_cpu_idle_thread(uint cpu);
#endif
void thread_set_name(const char *name);
void thread_set_priority(int priority);
thread_t *thread_create(const char *name, thread_start_routine entry, void *arg, int priority, size_t stack_size);
thread_t *thread_create_etc(thread_t *t, const char *name, thread_start_routine entry, void *arg, int priority, void *stack, size_t stack_size);
status_t thread_resume(thread_t *);
void thread_exit(int retcode) __NO_RETURN;
void thread_sleep(lk_time_t delay);
// thread_sleep() with WAIT_QUEUE_* flags: NO_ERROR once the delay has passed,
// or ERR_INTERRUPTED early under WAIT_QUEUE_INTERRUPTIBLE.
status_t thread_sleep_etc(lk_time_t delay, uint flags);
status_t thread_detach(thread_t *t);
status_t thread_join(thread_t *t, int *retcode, lk_time_t timeout);
status_t thread_detach_and_resume(thread_t *t);
status_t thread_set_real_time(thread_t *t);

void dump_thread(const thread_t *t);
void arch_dump_thread(const thread_t *t);

/* Recover the pc and frame pointer that a thread which is not currently
 * running will resume with, from wherever the architecture saved them at its
 * last context switch, so that its stack can be walked.
 *
 * Returns false if the architecture does not know how, which is the default.
 * The thread must not be THREAD_RUNNING: its registers are in the cpu, not
 * in the saved frame.
 */
bool arch_thread_get_backtrace_regs(const thread_t *t, uintptr_t *pc, uintptr_t *fp);
void dump_all_threads(void);
void dump_all_threads_unlocked(void);
void dump_threads_stats(void);
void dump_threads_stats_unlocked(void);

// Latch THREAD_SIGNAL_KILL on t. If t is blocked in an interruptible wait, it
// wakes with ERR_INTERRUPTED; if it is running on another cpu, that cpu is
// interrupted so a thread in user mode notices at once. LK never ends a thread
// from outside: t ends itself at a safe point.
void thread_signal_kill(thread_t *t);

// the signals latched on t
static inline uint32_t thread_signals(const thread_t *t) {
    return atomic_load_explicit(&t->signals, memory_order_acquire);
}

// scheduler routines
void thread_yield(void); // give up the cpu voluntarily
void thread_preempt(void); // get preempted (inserted into head of run queue)
void thread_block(void); // block on something and reschedule
void thread_unblock(thread_t *t, bool resched); // go back in the run queue

#ifdef WITH_LIB_UTHREAD
void uthread_context_switch(thread_t *oldthread, thread_t *newthread);
#endif

// called on every timer tick for the scheduler to do quantum expiration
struct timer;
enum handler_return thread_timer_tick(struct timer *, lk_time_t now, void *arg);

// the current thread
static inline thread_t *get_current_thread(void) {
    return arch_get_current_thread();
}

static inline void set_current_thread(thread_t *t) {
    arch_set_current_thread(t);
}

// list of all threads, unsafe to traverse without holding thread_lock
extern struct list_node thread_list;

// scheduler lock
extern spin_lock_t thread_lock;

#define THREAD_LOCK(state) arch_interrupt_saved_state_t state = spin_lock_irqsave(&thread_lock)
#define THREAD_UNLOCK(state) spin_unlock_irqrestore(&thread_lock, state)

static inline bool thread_lock_held(void) {
    return spin_lock_held(&thread_lock);
}

// SMP related accessors
static inline int thread_curr_cpu(const thread_t *t) {
#if WITH_SMP
    return t->curr_cpu;
#else
    return 0;
#endif
}

static inline int thread_pinned_cpu(const thread_t *t) {
#if WITH_SMP
    return t->pinned_cpu;
#else
    return -1;
#endif
}

static inline void thread_set_curr_cpu(thread_t *t, int cpu) {
#if WITH_SMP
    t->curr_cpu = cpu;
#endif
}

#if WITH_SMP
// Set CPU affinity (-1 unpins). Must not be called with thread_lock held.
// Pinning the calling thread to another CPU migrates synchronously; interrupts
// must be enabled and the target CPU active. A concurrent affinity update while
// queued takes precedence. Pinning a READY thread wakes its target CPU.
// A thread running on another CPU is not forced to reschedule; it can move only
// at that CPU's next reschedule, without waking the destination CPU.
// Blocked, sleeping or suspended threads only record the new affinity.
void thread_set_pinned_cpu(thread_t *t, int cpu);
#else
static inline void thread_set_pinned_cpu(thread_t *t, int cpu) {}
#endif

// thread local storage
static inline __ALWAYS_INLINE uintptr_t tls_get(uint entry) {
    return get_current_thread()->tls[entry];
}

static inline __ALWAYS_INLINE uintptr_t __tls_set(uint entry, uintptr_t val) {
    uintptr_t oldval = get_current_thread()->tls[entry];
    get_current_thread()->tls[entry] = val;
    return oldval;
}

#define tls_set(e,v) \
    ({ \
        STATIC_ASSERT((e) < MAX_TLS_ENTRY); \
        __tls_set(e, v); \
    })

// thread level statistics
#if THREAD_STATS
struct thread_stats {
    lk_bigtime_t idle_time;
    lk_bigtime_t last_idle_timestamp;
    ulong reschedules;
    ulong context_switches;
    ulong preempts;
    ulong yields;
    ulong interrupts; // platform code increment this
    ulong timer_ints; // timer code increment this
    ulong timers; // timer code increment this

#if WITH_SMP
    ulong reschedule_ipis;
#endif
};

extern struct thread_stats thread_stats[SMP_MAX_CPUS];

#define THREAD_STATS_INC(name) do { thread_stats[arch_curr_cpu_num()].name++; } while(0)

#else

#define THREAD_STATS_INC(name) do { } while (0)

#endif

__END_CDECLS
