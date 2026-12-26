/*
 * WinePS4: the fast waits' table (port/ps4_ntsync.c) as both of its users see it: the Unix side of ntdll
 * and wineserver (through NTSYNC_IOCTL), and (v01.14) wow64.dll's 32-bit fast path (dlls/wow64/sync.c),
 * which takes, sets and releases objects right there, with no crossing into the Unix side, when nothing
 * has to wait. Nothing here needs a C library: the kernel is called directly (FreeBSD's system calls).
 */
#ifndef __WINE_PS4_FASTSYNC_H
#define __WINE_PS4_FASTSYNC_H

#define PS4FS_SLOTS      32768        /* objects (slot 0 unused) */
#define PS4FS_SLOT_BITS  15
#define PS4FS_GEN_MASK   0x1fff       /* 13 bits: the id fits wineserver's reply (get_inproc_sync_fd) */
#define PS4FS_WAITS      2048         /* wait blocks: threads waiting at once */
#define PS4FS_MAX_WAIT   64
#define PS4FS_ID_BASE    0x40000000
#define PS4FS_MAGIC      0x4e535951   /* (v01.58: the objects count the blocks that wait on them) */

/* the private NtQueryInformationProcess class wow64.dll asks the table's place with (v01.58: 0x5037, 0x5035
 * and 0x5034 before, so that a wow64.dll of an older package, which knows the older table, gets no fast path) */
#define PS4FS_INFO_CLASS 0x5037
/* (v01.57) the one ntdll.dll itself asks for the timer below with (struct ps4fs_timer), fast waits or not */
#define PS4FS_TIMER_CLASS 0x5036

enum { PS4FS_FREE, PS4FS_SEM, PS4FS_MUTEX, PS4FS_EVENT };

struct ps4fs_obj
{
    unsigned int type;
    unsigned int gen;
    unsigned int a;       /* sem: count; mutex: count; event: signaled */
    unsigned int b;       /* sem: max; mutex: owner; event: manual */
    unsigned int dead;    /* mutex: its owner died holding it */
    /* (v01.58) by the slot, whatever object it holds: these outlive the object */
    unsigned int waits;   /* how often the blocks in the list name this slot */
    unsigned int waiter;  /* waits 1: the block that does (index + 1), if known */
    unsigned int pad;
};

struct ps4fs_wait
{
    volatile unsigned int state;   /* 0: waiting; 1: done (result set, out of the list) */
    volatile unsigned int used;    /* 0: free; its thread's ticket (v01.58: who swaps it for 0 frees the block) */
    unsigned int next, prev;       /* the list of waiting blocks (index + 1; 0: none) */
    unsigned int tid;
    int          pid;
    unsigned int all;
    unsigned int count;
    unsigned int alert;            /* 0: none */
    unsigned int result;           /* the index met (count: the alert) */
    unsigned int abandoned;
    unsigned int serial;           /* (v01.57) moves on when wineserver frees the block for its thread */
    unsigned int objs[PS4FS_MAX_WAIT];
};

struct ps4fs_head
{
    unsigned int magic;
    volatile unsigned int lock_waiters;  /* threads sleeping for the lock */
    /* low 32 bits: who holds it (0: nobody; a Unix thread: its kernel thread id; wow64.dll: 0x80000000 |
     * its Windows thread id); above them: PS4FS_LOCK_PID, its process, and PS4FS_LOCK_SIG, signals that came
     * while it was held (sent again at the unlock) */
    volatile unsigned long long lock;
    unsigned int n_healed;          /* (v01.57; since the table was made) waits a lost wake-up had left asleep */
    unsigned int next_slot;         /* where the search for a free slot starts */
    unsigned int used;              /* objects in use */
    unsigned int head, tail;        /* the list of waiting blocks */
    unsigned int next_wait;
    /* counts for the request profile (since the last report) */
    volatile unsigned int n_ops, n_waits, n_slept, n_woken, n_slices, n_full, n_quick, n_pe, n_pe_quick;
    volatile unsigned int n_pe_qpc, n_pe_yield;  /* (v01.17) wow64.dll's timer reads and yields */
    unsigned int n_broken;          /* (v01.57; since the table was made) times the lock was taken from a dead process */
    int server_pid;                 /* (v01.57) wineserver's process, which lives as long as the table */
    unsigned int plain;             /* (v01.58) 1: every signal walks the whole list, wakes under the lock, as before */
    volatile unsigned int n_walked; /* (v01.58) blocks looked at by signals, since the last report */
    unsigned int pad[1024 - 25];
};

/* what wow64.dll is told (PS4FS_INFO_CLASS); head NULL: no fast path */
struct ps4fs_info
{
    struct ps4fs_head *head;
    struct ps4fs_obj  *objs;
    struct ps4fs_wait *waits;
    void             **cache;          /* dlls/ntdll/unix/sync.c's inproc_sync_cache: blocks of entries */
    unsigned int       cache_block;    /* entries in a block */
    unsigned int       cache_entries;  /* blocks */
    int                pid;
    unsigned int       pad;
    /* (v01.17) the performance counter (100 ns ticks) from the CPU's time stamp counter, in step with
     * ntdll's monotonic_counter(): ticks = ticks_base + ((tsc - tsc_base) * tsc_mul) >> 32; tsc_mul 0: off */
    unsigned long long tsc_base, ticks_base, tsc_mul;
    unsigned int       yield;          /* (v01.17) yields straight to the kernel */
    unsigned int       pad2;
};

/* (v01.57) the same counter for 64-bit programs (dlls/ntdll/time.c); tsc_mul 0: off */
struct ps4fs_timer
{
    unsigned long long tsc_base, ticks_base, tsc_mul;
};

/* --- the kernel --- */

/* (long long, not long: wow64.dll is a Windows DLL, where long is 32 bits) */
#ifndef PS4FS_TEST  /* (tests/fastsync.c has its own) */
static inline long long ps4fs_syscall( long long number, long long a, long long b, long long c, long long d, long long e )
{
    register long long r10 __asm__( "r10" ) = d;
    register long long r8 __asm__( "r8" ) = e;
    long long ret;
    unsigned char failed;

#ifdef _WIN32
    /* (v01.15) The PS4's CPU is an AMD: the kernel's SYSRET back leaves %ss's hidden attributes as they were
     * in the kernel (after a sleep: unusable), which 64-bit code ignores but 32-bit code doesn't: wow64cpu
     * goes back to the program with a far jump that keeps %ss, and its next stack access faulted (GTA IV's
     * crash in v01.14). Loading %ss again (its selector unchanged) takes the GDT entry's attributes. The
     * Unix side's calls are put right by the syscall dispatcher's own way back (the FS switch's full iret). */
    __asm__ volatile( "syscall\n\tsetc %1\n\tmovw %%ss,%%cx\n\tmovw %%cx,%%ss"
                      : "=a" (ret), "=qm" (failed), "+r" (r10), "+r" (r8)
                      : "a" (number), "D" (a), "S" (b), "d" (c)
                      : "rcx", "r9", "r11", "memory", "cc" );
#else
    __asm__ volatile( "syscall\n\tsetc %1"
                      : "=a" (ret), "=qm" (failed), "+r" (r10), "+r" (r8)
                      : "a" (number), "D" (a), "S" (b), "d" (c)
                      : "rcx", "r9", "r11", "memory", "cc" );
#endif
    return failed ? -ret : ret;  /* (failed: minus the error number) */
}
#endif

#define PS4FS_SYS_kill          37
#define PS4FS_SYS_thr_self      432
#define PS4FS_SYS_thr_kill      433
#define PS4FS_SYS_sched_yield   331
#define PS4FS_SYS_umtx_op       454
#define PS4FS_UMTX_WAIT         2    /* compares a 64-bit word */
#define PS4FS_UMTX_WAKE         3
#define PS4FS_UMTX_WAIT_UINT    11
#define PS4FS_ESRCH             3

struct ps4fs_timespec { long long sec, nsec; };

static inline unsigned long long ps4fs_rdtsc( void )
{
    unsigned int lo, hi;
    __asm__ volatile( "rdtsc" : "=a" (lo), "=d" (hi) );
    return ((unsigned long long)hi << 32) | lo;
}

static inline void ps4fs_wake( volatile void *addr, int count )
{
    ps4fs_syscall( PS4FS_SYS_umtx_op, (long long)addr, PS4FS_UMTX_WAKE, count, 0, 0 );
}

/* --- the table's lock --- */

/* (v01.57) The lock word's high half: 24 bits of its holder's process id, and the signals that came while it
 * was held: only SIGINT, SIGQUIT and SIGUSR1 are put off (dlls/ntdll/unix/signal_x86_64.c). Until v01.56 the
 * process id was a field of its own, written after the lock was taken and cleared before it was given back: a
 * process killed in between (a crash, a game closed in the Task Manager) left a lock no one knew the holder
 * of, and every program and wineserver waited for it for good. */
#define PS4FS_LOCK_PID( pid )  ((unsigned long long)((pid) & 0xffffff) << 32)
#define PS4FS_PID_OF( lock )   ((int)(((lock) >> 32) & 0xffffff))

static inline unsigned long long ps4fs_lock_sig( int sig )
{
    return sig == 2 ? 1ull << 56 : sig == 3 ? 1ull << 57 : sig == 30 ? 1ull << 58 : 0;
}

/* Has the process ended? The kernel says "no such process" of one it doesn't let this process see, too (in
 * another jail): only a process that sees wineserver's, which lives, can tell. The others leave it to wineserver. */
static inline int ps4fs_process_gone( const struct ps4fs_head *h, int pid )
{
    return pid && ps4fs_syscall( PS4FS_SYS_kill, pid, 0, 0, 0, 0 ) == -PS4FS_ESRCH &&
           h->server_pid && ps4fs_syscall( PS4FS_SYS_kill, h->server_pid, 0, 0, 0, 0 ) != -PS4FS_ESRCH;
}

/* (v01.58) threads to wake once the table's lock is given back */
struct ps4fs_wakes
{
    unsigned int           count;
    volatile unsigned int *state[15];
};

static inline void ps4fs_wake_all( struct ps4fs_wakes *wakes )
{
    unsigned int i;

    for (i = 0; i < wakes->count; i++) ps4fs_wake( wakes->state[i], 1 );
    wakes->count = 0;
}

static inline int ps4fs_try_meet( struct ps4fs_head *h, struct ps4fs_obj *objs, struct ps4fs_wait *waits,
                                  struct ps4fs_wait *w, struct ps4fs_wakes *wakes );
static inline void ps4fs_list_add( struct ps4fs_head *h, struct ps4fs_obj *objs, struct ps4fs_wait *waits,
                                   struct ps4fs_wait *w );

/* (v01.57) the lock was taken from a process that died holding it, anywhere in the middle of its work: the list
 * of waiting blocks is made again from the blocks themselves (in the order they were given out), without that
 * process's, and those that can be met are */
static __attribute__((noinline,unused)) void ps4fs_repair( struct ps4fs_head *h, int dead )
{
    struct ps4fs_obj *objs = (struct ps4fs_obj *)(h + 1);
    struct ps4fs_wait *waits = (struct ps4fs_wait *)(objs + PS4FS_SLOTS), *w;
    struct ps4fs_wakes wakes;
    unsigned int i, k, next;

    wakes.count = 0;
    h->n_broken++;
    h->head = h->tail = 0;
    for (i = 0; i < PS4FS_SLOTS; i++) objs[i].waits = objs[i].waiter = 0;
    for (k = 0; k < PS4FS_WAITS; k++)
    {
        i = (h->next_wait + k) % PS4FS_WAITS;
        w = &waits[i];
        if (!w->used) continue;
        if (w->pid == dead)
        {
            w->serial++;
            w->used = 0;
            continue;
        }
        if (w->state) continue;  /* (met: its thread is about to see it) */
        ps4fs_list_add( h, objs, waits, w );
    }
    for (i = h->head; i; i = next)
    {
        next = waits[i - 1].next;
        ps4fs_try_meet( h, objs, waits, &waits[i - 1], &wakes );
    }
    ps4fs_wake_all( &wakes );
}

static inline void ps4fs_lock( struct ps4fs_head *h, unsigned int tid, int pid )
{
    const unsigned long long me = PS4FS_LOCK_PID( pid ) | tid;
    unsigned long long cur, last = 0;
    unsigned int i, slept = 0;

    if (__sync_bool_compare_and_swap( &h->lock, 0, me )) return;
    for (i = 0; i < 100; i++)
    {
        __builtin_ia32_pause();
        if (!h->lock && __sync_bool_compare_and_swap( &h->lock, 0, me )) return;
    }
    __sync_fetch_and_add( &h->lock_waiters, 1 );
    for (;;)
    {
        struct ps4fs_timespec ts = { 0, 20 * 1000000 };
        if (!(cur = h->lock))
        {
            if (__sync_bool_compare_and_swap( &h->lock, 0, me )) break;
            continue;
        }
        ps4fs_syscall( PS4FS_SYS_umtx_op, (long long)&h->lock, PS4FS_UMTX_WAIT, (long long)cur, 0, (long long)&ts );
        if (cur != last) last = cur, slept = 0;
        if (++slept >= 25)  /* the same holder for 0.5 s: has its process died? (0.5 s: killed ones are reaped) */
        {
            slept = 0;
            if (PS4FS_PID_OF( cur ) != (pid & 0xffffff) && ps4fs_process_gone( h, PS4FS_PID_OF( cur ) ) &&
                __sync_bool_compare_and_swap( &h->lock, cur, me ))
            {
                ps4fs_repair( h, PS4FS_PID_OF( cur ) );
                break;
            }
        }
    }
    __sync_fetch_and_sub( &h->lock_waiters, 1 );
}

/* a signal for the thread that holds the lock (holder: as it took it): 1 if it does, the signal noted */
static inline int ps4fs_note_signal( struct ps4fs_head *h, unsigned int holder, int pid, int sig )
{
    const unsigned long long bit = ps4fs_lock_sig( sig );
    unsigned long long cur;

    if (!holder || !bit) return 0;
    for (;;)
    {
        cur = h->lock;
        if ((unsigned int)cur != holder || PS4FS_PID_OF( cur ) != (pid & 0xffffff)) return 0;
        if (__sync_bool_compare_and_swap( &h->lock, cur, cur | bit )) return 1;
    }
}

/* returns the signals that came while it was held (bit n: signal n) */
static inline unsigned int ps4fs_unlock( struct ps4fs_head *h )
{
    unsigned long long old;

    old = __sync_lock_test_and_set( &h->lock, 0 );  /* (xchg: a full barrier) */
    if (h->lock_waiters) ps4fs_wake( &h->lock, 1 );
    if (!(old >> 56)) return 0;
    return (old & ps4fs_lock_sig( 2 ) ? 1u << 2 : 0) | (old & ps4fs_lock_sig( 3 ) ? 1u << 3 : 0) |
           (old & ps4fs_lock_sig( 30 ) ? 1u << 30 : 0);
}

/* --- objects (the lock held, but for ps4fs_get / ps4fs_can_take in quick looks) --- */

static inline struct ps4fs_obj *ps4fs_get( struct ps4fs_obj *objs, unsigned int id )
{
    unsigned int slot = id & ((1u << PS4FS_SLOT_BITS) - 1);

    if ((id & ~0x3fffffffu) != PS4FS_ID_BASE || !slot || slot >= PS4FS_SLOTS) return 0;
    if (objs[slot].type == PS4FS_FREE || objs[slot].gen != ((id >> PS4FS_SLOT_BITS) & PS4FS_GEN_MASK)) return 0;
    return &objs[slot];
}

static inline int ps4fs_can_take( const struct ps4fs_obj *o, unsigned int tid )
{
    switch (o->type)
    {
    case PS4FS_SEM:   return o->a > 0;
    case PS4FS_MUTEX: return o->a == 0 || o->b == tid;
    case PS4FS_EVENT: return o->a != 0;
    }
    return 0;
}

/* returns 1 if the mutex had been abandoned */
static inline int ps4fs_take( struct ps4fs_obj *o, unsigned int tid )
{
    int abandoned = 0;

    switch (o->type)
    {
    case PS4FS_SEM:
        o->a--;
        break;
    case PS4FS_MUTEX:
        o->a++;
        o->b = tid;
        if (o->dead) { o->dead = 0; abandoned = 1; }
        break;
    case PS4FS_EVENT:
        if (!o->b) o->a = 0;
        break;
    }
    return abandoned;
}

/* (v01.58) A signal looked through every block in the list for those that wait on its object: every sleeping
 * wait of every process, a cache line or two each, with the table's one lock held. The slots count the blocks
 * that name them now, and remember the block if it is the only one: a signal no one waits for looks at none,
 * and most others at one. */
static inline void ps4fs_count_in( struct ps4fs_obj *objs, unsigned int id, unsigned int block )
{
    struct ps4fs_obj *o = &objs[id & (PS4FS_SLOTS - 1)];

    o->waiter = o->waits++ ? 0 : block;
}

static inline void ps4fs_count_out( struct ps4fs_obj *objs, unsigned int id )
{
    struct ps4fs_obj *o = &objs[id & (PS4FS_SLOTS - 1)];

    if (o->waits) o->waits--;
    o->waiter = 0;
}

static inline void ps4fs_list_add( struct ps4fs_head *h, struct ps4fs_obj *objs, struct ps4fs_wait *waits,
                                   struct ps4fs_wait *w )
{
    const unsigned int me = (unsigned int)(w - waits) + 1;
    unsigned int i;

    w->next = 0;
    w->prev = h->tail;
    if (h->tail) waits[h->tail - 1].next = me; else h->head = me;
    h->tail = me;
    for (i = 0; i < w->count; i++) ps4fs_count_in( objs, w->objs[i], me );
    if (w->alert) ps4fs_count_in( objs, w->alert, me );
}

static inline void ps4fs_list_remove( struct ps4fs_head *h, struct ps4fs_obj *objs, struct ps4fs_wait *waits,
                                      struct ps4fs_wait *w )
{
    unsigned int i;

    for (i = 0; i < w->count; i++) ps4fs_count_out( objs, w->objs[i] );
    if (w->alert) ps4fs_count_out( objs, w->alert );
    if (w->prev) waits[w->prev - 1].next = w->next; else h->head = w->next;
    if (w->next) waits[w->next - 1].prev = w->prev; else h->tail = w->prev;
    w->next = w->prev = 0;
}

/* what a block waits for is there: takes it and fills in the answer; 1: it was. The list isn't touched */
static inline int ps4fs_take_for( struct ps4fs_obj *objs, struct ps4fs_wait *w )
{
    struct ps4fs_obj *o;
    unsigned int i;

    if (w->all)
    {
        for (i = 0; i < w->count; i++)
            if (!(o = ps4fs_get( objs, w->objs[i] )) || !ps4fs_can_take( o, w->tid )) break;
        if (i == w->count)
        {
            w->abandoned = 0;
            for (i = 0; i < w->count; i++) w->abandoned |= ps4fs_take( ps4fs_get( objs, w->objs[i] ), w->tid );
            w->result = 0;
            return 1;
        }
    }
    else
    {
        for (i = 0; i < w->count; i++)
        {
            if ((o = ps4fs_get( objs, w->objs[i] )) && ps4fs_can_take( o, w->tid ))
            {
                w->abandoned = ps4fs_take( o, w->tid );
                w->result = i;
                return 1;
            }
        }
    }
    if (w->alert && (o = ps4fs_get( objs, w->alert )) && ps4fs_can_take( o, w->tid ))
    {
        ps4fs_take( o, w->tid );
        w->abandoned = 0;
        w->result = w->count;
        return 1;
    }
    return 0;
}

/* tries to meet a waiting block now; 1: met, out of the list (and its thread to be woken, if it is another's) */
static inline int ps4fs_try_meet( struct ps4fs_head *h, struct ps4fs_obj *objs, struct ps4fs_wait *waits,
                                  struct ps4fs_wait *w, struct ps4fs_wakes *wakes )
{
    if (!ps4fs_take_for( objs, w )) return 0;
    ps4fs_list_remove( h, objs, waits, w );
    __sync_synchronize();
    w->state = 1;
    /* (v01.58) The thread wakes after the unlock: it ran into the lock that its waker still held, spun and went
     * to sleep again. The block may be another wait's by then: that thread looks at its word and sleeps on. */
    if (wakes)
    {
        if (h->plain || wakes->count == sizeof(wakes->state) / sizeof(wakes->state[0])) ps4fs_wake( &w->state, 1 );
        else wakes->state[wakes->count++] = &w->state;
        h->n_woken++;
    }
    return 1;
}

/* how often a block names an object */
static inline unsigned int ps4fs_waits_on( const struct ps4fs_wait *w, unsigned int id )
{
    unsigned int i, n = w->alert == id;

    for (i = 0; i < w->count; i++) n += w->objs[i] == id;
    return n;
}

/* an object may be takeable now: meet the blocks that wait on it, first come first */
static inline void ps4fs_wake_waiters( struct ps4fs_head *h, struct ps4fs_obj *objs, struct ps4fs_wait *waits,
                                       unsigned int id, struct ps4fs_wakes *wakes )
{
    struct ps4fs_obj *o = &objs[id & (PS4FS_SLOTS - 1)];
    unsigned int i = h->head, left = h->plain ? ~0u : o->waits, walked = 0, n;

    if (left == 1 && o->waiter) i = o->waiter;
    while (i && left)
    {
        struct ps4fs_wait *w = &waits[i - 1];
        unsigned int next = w->next;

        walked++;
        if ((n = ps4fs_waits_on( w, id )))
        {
            left -= n < left ? n : left;
            ps4fs_try_meet( h, objs, waits, w, wakes );
            /* nothing left to take? (a mutex now held may still be taken by its owner's other waits) */
            if (!ps4fs_get( objs, id )) break;
            if (o->type != PS4FS_MUTEX && !o->a) break;
        }
        i = next;
    }
    h->n_walked += walked;
}

#endif /* __WINE_PS4_FASTSYNC_H */
