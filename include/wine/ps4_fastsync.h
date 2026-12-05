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
#define PS4FS_MAGIC      0x4e53594f   /* (v01.14: a 64-bit lock word) */

/* the private NtQueryInformationProcess class wow64.dll asks the table's place with */
#define PS4FS_INFO_CLASS 0x5034

enum { PS4FS_FREE, PS4FS_SEM, PS4FS_MUTEX, PS4FS_EVENT };

struct ps4fs_obj
{
    unsigned int type;
    unsigned int gen;
    unsigned int a;       /* sem: count; mutex: count; event: signaled */
    unsigned int b;       /* sem: max; mutex: owner; event: manual */
    unsigned int dead;    /* mutex: its owner died holding it */
    unsigned int pad[3];
};

struct ps4fs_wait
{
    volatile unsigned int state;   /* 0: waiting; 1: done (result set, out of the list) */
    unsigned int used;
    unsigned int next, prev;       /* the list of waiting blocks (index + 1; 0: none) */
    unsigned int tid;
    int          pid;
    unsigned int all;
    unsigned int count;
    unsigned int alert;            /* 0: none */
    unsigned int result;           /* the index met (count: the alert) */
    unsigned int abandoned;
    unsigned int pad;
    unsigned int objs[PS4FS_MAX_WAIT];
};

struct ps4fs_head
{
    unsigned int magic;
    volatile unsigned int lock_waiters;  /* threads sleeping for the lock */
    /* low 32 bits: who holds it (0: nobody; a Unix thread: its kernel thread id; wow64.dll: 0x80000000 |
     * its Windows thread id); high 32 bits: signals that came while it was held (sent again at the unlock) */
    volatile unsigned long long lock;
    volatile int lock_pid;
    unsigned int next_slot;         /* where the search for a free slot starts */
    unsigned int used;              /* objects in use */
    unsigned int head, tail;        /* the list of waiting blocks */
    unsigned int next_wait;
    /* counts for the request profile (since the last report) */
    volatile unsigned int n_ops, n_waits, n_slept, n_woken, n_slices, n_full, n_quick, n_pe, n_pe_quick;
    volatile unsigned int n_pe_qpc, n_pe_yield;  /* (v01.17) wow64.dll's timer reads and yields */
    unsigned int pad[1024 - 21];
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

/* --- the kernel --- */

/* (long long, not long: wow64.dll is a Windows DLL, where long is 32 bits) */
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

static inline void ps4fs_lock( struct ps4fs_head *h, unsigned int me, int pid )
{
    unsigned long long cur;
    unsigned int i, slept = 0;

    if (__sync_bool_compare_and_swap( &h->lock, 0, me )) goto got;
    for (i = 0; i < 100; i++)
    {
        __builtin_ia32_pause();
        if (!h->lock && __sync_bool_compare_and_swap( &h->lock, 0, me )) goto got;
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
        if (++slept == 100)  /* 2 s: has its holder's process died? */
        {
            int holder = h->lock_pid;
            slept = 0;
            if (holder && holder != pid && ps4fs_syscall( PS4FS_SYS_kill, holder, 0, 0, 0, 0 ) == -PS4FS_ESRCH)
                __sync_bool_compare_and_swap( &h->lock, cur, 0 );
        }
    }
    __sync_fetch_and_sub( &h->lock_waiters, 1 );
got:
    h->lock_pid = pid;
}

/* returns the signals that came while it was held (bit n: signal n) */
static inline unsigned int ps4fs_unlock( struct ps4fs_head *h )
{
    unsigned long long old;

    h->lock_pid = 0;
    old = __sync_lock_test_and_set( &h->lock, 0 );  /* (xchg: a full barrier) */
    if (h->lock_waiters) ps4fs_wake( &h->lock, 1 );
    return (unsigned int)(old >> 32);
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

static inline void ps4fs_list_remove( struct ps4fs_head *h, struct ps4fs_wait *waits, struct ps4fs_wait *w )
{
    if (w->prev) waits[w->prev - 1].next = w->next; else h->head = w->next;
    if (w->next) waits[w->next - 1].prev = w->prev; else h->tail = w->prev;
    w->next = w->prev = 0;
}

/* tries to meet a waiting block now; 1: met, out of the list (and woken if another's) */
static inline int ps4fs_try_meet( struct ps4fs_head *h, struct ps4fs_obj *objs, struct ps4fs_wait *waits,
                                  struct ps4fs_wait *w, int wake )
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
            goto met;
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
                goto met;
            }
        }
    }
    if (w->alert && (o = ps4fs_get( objs, w->alert )) && ps4fs_can_take( o, w->tid ))
    {
        ps4fs_take( o, w->tid );
        w->abandoned = 0;
        w->result = w->count;
        goto met;
    }
    return 0;

met:
    ps4fs_list_remove( h, waits, w );
    __sync_synchronize();
    w->state = 1;
    if (wake)
    {
        ps4fs_wake( &w->state, 1 );
        h->n_woken++;
    }
    return 1;
}

static inline int ps4fs_waits_on( const struct ps4fs_wait *w, unsigned int id )
{
    unsigned int i;
    if (w->alert == id) return 1;
    for (i = 0; i < w->count; i++) if (w->objs[i] == id) return 1;
    return 0;
}

/* an object may be takeable now: meet the blocks that wait on it, first come first */
static inline void ps4fs_wake_waiters( struct ps4fs_head *h, struct ps4fs_obj *objs, struct ps4fs_wait *waits,
                                       unsigned int id )
{
    unsigned int i = h->head;

    while (i)
    {
        struct ps4fs_wait *w = &waits[i - 1];
        unsigned int next = w->next;
        struct ps4fs_obj *o;

        if (ps4fs_waits_on( w, id ))
        {
            ps4fs_try_meet( h, objs, waits, w, 1 );
            /* nothing left to take? (a mutex now held may still be taken by its owner's other waits) */
            if (!(o = ps4fs_get( objs, id ))) break;
            if (o->type != PS4FS_MUTEX && !o->a) break;
        }
        i = next;
    }
}

#endif /* __WINE_PS4_FASTSYNC_H */
