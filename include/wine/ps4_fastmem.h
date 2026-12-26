/*
 * WinePS4 (v01.58): copying, filling and comparing memory with SSE2, for ntdll.dll and the C runtimes.
 *
 * ntdll.dll's memcpy, memmove and memcmp went byte by byte (RtlMoveMemory, RtlReAllocateHeap and everything
 * inside it); the C runtimes' memmove picks its way through movsb, movsw and movsl to an aligned address, with
 * a branch each that small copies of mixed sizes mispredict, and memcmp compares 8 bytes at a time.
 *
 * Here a small block (up to 96 bytes) is read whole into registers and written from both ends, the two halves
 * overlapping in the middle: a few branches on the size, no loop. Larger ones are written 64 bytes at a time to
 * an aligned address, their unaligned ends apart. Overlapping blocks are copied as memmove does; nothing outside
 * the blocks is read or written. tests/crt/memtest.c of WinePS4 checks all of it at the edge of a page.
 *
 * WINEPS4_FAST_COPY=0: the functions as before.
 */
#ifndef __WINE_PS4_FASTMEM_H
#define __WINE_PS4_FASTMEM_H

#if defined(__i386__) || (defined(__x86_64__) && !defined(__arm64ec__))
#define PS4_FASTMEM

#ifdef __i386__
#define PS4MEM_FUNC static __attribute__((noinline,unused,target("sse2")))
#else
#define PS4MEM_FUNC static inline __attribute__((always_inline,unused))
#endif

typedef char ps4mem_v16 __attribute__((vector_size(16)));
typedef char ps4mem_v16u __attribute__((vector_size(16),aligned(1),may_alias));
typedef char ps4mem_v16a __attribute__((vector_size(16),may_alias));
typedef unsigned long long ps4mem_u64 __attribute__((aligned(1),may_alias));
typedef unsigned int ps4mem_u32 __attribute__((aligned(1),may_alias));

/* (keeps the compilers from making a call to memcpy or memset of a loop, which would be a call to itself) */
#define PS4MEM_LOOP()  __asm__ __volatile__( "" ::: "memory" )

#define PS4MEM_LD( p )      ((ps4mem_v16)*(const ps4mem_v16u *)(p))
#define PS4MEM_ST( p, v )   (*(ps4mem_v16u *)(p) = (ps4mem_v16u)(v))
#define PS4MEM_STA( p, v )  (*(ps4mem_v16a *)(p) = (ps4mem_v16a)(v))

PS4MEM_FUNC void *ps4_fast_memmove( void *dst, const void *src, size_t n )
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    ps4mem_v16 a, b, c, e, f, g;

    if (n <= 16)
    {
        if (n >= 8)
        {
            unsigned long long x = *(const ps4mem_u64 *)s, y = *(const ps4mem_u64 *)(s + n - 8);
            *(ps4mem_u64 *)d = x;
            *(ps4mem_u64 *)(d + n - 8) = y;
        }
        else if (n >= 4)
        {
            unsigned int x = *(const ps4mem_u32 *)s, y = *(const ps4mem_u32 *)(s + n - 4);
            *(ps4mem_u32 *)d = x;
            *(ps4mem_u32 *)(d + n - 4) = y;
        }
        else if (n)
        {
            unsigned char x = s[0], y = s[n / 2], z = s[n - 1];
            d[0] = x;
            d[n / 2] = y;
            d[n - 1] = z;
        }
        return dst;
    }
    if (n <= 32)
    {
        a = PS4MEM_LD( s ); b = PS4MEM_LD( s + n - 16 );
        PS4MEM_ST( d, a ); PS4MEM_ST( d + n - 16, b );
        return dst;
    }
    if (n <= 96)
    {
        a = PS4MEM_LD( s ); b = PS4MEM_LD( s + 16 ); c = PS4MEM_LD( s + n - 32 ); e = PS4MEM_LD( s + n - 16 );
        if (n > 64)
        {
            f = PS4MEM_LD( s + 32 ); g = PS4MEM_LD( s + n - 48 );
            PS4MEM_ST( d + 32, f ); PS4MEM_ST( d + n - 48, g );
        }
        PS4MEM_ST( d, a ); PS4MEM_ST( d + 16, b ); PS4MEM_ST( d + n - 32, c ); PS4MEM_ST( d + n - 16, e );
        return dst;
    }
    if ((size_t)(d - s) >= n)  /* forwards */
    {
        unsigned char *end = d + n;
        const unsigned char *send = s + n;
        const size_t skip = 16 - ((size_t)d & 15);

        /* (the ends are read first: with an overlap the loop writes over them) */
        a = PS4MEM_LD( s ); e = PS4MEM_LD( send - 32 ); f = PS4MEM_LD( send - 16 );
        s += skip;
        g = PS4MEM_LD( s ); b = PS4MEM_LD( s + 16 );
        PS4MEM_ST( d, a );
        d += skip;
        PS4MEM_STA( d, g ); PS4MEM_STA( d + 16, b );
        s += 32; d += 32;
        while ((size_t)(end - d) > 64)
        {
            PS4MEM_LOOP();
            a = PS4MEM_LD( s ); b = PS4MEM_LD( s + 16 ); c = PS4MEM_LD( s + 32 ); g = PS4MEM_LD( s + 48 );
            PS4MEM_STA( d, a ); PS4MEM_STA( d + 16, b ); PS4MEM_STA( d + 32, c ); PS4MEM_STA( d + 48, g );
            s += 64; d += 64;
        }
        if ((size_t)(end - d) > 32)
        {
            a = PS4MEM_LD( s ); b = PS4MEM_LD( s + 16 );
            PS4MEM_STA( d, a ); PS4MEM_STA( d + 16, b );
        }
        PS4MEM_ST( end - 32, e ); PS4MEM_ST( end - 16, f );
        return dst;
    }
    /* backwards */
    {
        unsigned char *end = d + n;
        const unsigned char *send = s + n;
        const size_t skip = ((size_t)end & 15) ? ((size_t)end & 15) : 16;

        a = PS4MEM_LD( send - 16 ); e = PS4MEM_LD( s ); f = PS4MEM_LD( s + 16 );
        send -= skip;
        g = PS4MEM_LD( send - 16 ); b = PS4MEM_LD( send - 32 );
        PS4MEM_ST( end - 16, a );
        end -= skip;
        PS4MEM_STA( end - 16, g ); PS4MEM_STA( end - 32, b );
        send -= 32; end -= 32;
        while ((size_t)(end - d) > 64)
        {
            PS4MEM_LOOP();
            a = PS4MEM_LD( send - 16 ); b = PS4MEM_LD( send - 32 ); c = PS4MEM_LD( send - 48 ); g = PS4MEM_LD( send - 64 );
            PS4MEM_STA( end - 16, a ); PS4MEM_STA( end - 32, b ); PS4MEM_STA( end - 48, c ); PS4MEM_STA( end - 64, g );
            send -= 64; end -= 64;
        }
        if ((size_t)(end - d) > 32)
        {
            a = PS4MEM_LD( send - 16 ); b = PS4MEM_LD( send - 32 );
            PS4MEM_STA( end - 16, a ); PS4MEM_STA( end - 32, b );
        }
        PS4MEM_ST( d, e ); PS4MEM_ST( d + 16, f );
        return dst;
    }
}

/* a block larger than 64 bytes */
PS4MEM_FUNC void *ps4_fast_memset64( void *dst, int ch, size_t n )
{
    unsigned char *d = dst, *end = d + n;
    const char k = (char)ch;
    const ps4mem_v16 v = { k, k, k, k, k, k, k, k, k, k, k, k, k, k, k, k };

    PS4MEM_ST( d, v ); PS4MEM_ST( d + 16, v ); PS4MEM_ST( end - 32, v ); PS4MEM_ST( end - 16, v );
    d = (unsigned char *)(((size_t)d + 32) & ~(size_t)15);
    while ((size_t)(end - d) > 64)
    {
        PS4MEM_LOOP();
        PS4MEM_STA( d, v ); PS4MEM_STA( d + 16, v ); PS4MEM_STA( d + 32, v ); PS4MEM_STA( d + 48, v );
        d += 64;
    }
    if ((size_t)(end - d) > 32)
    {
        PS4MEM_STA( d, v ); PS4MEM_STA( d + 16, v );
    }
    return dst;
}

#define PS4MEM_EQ( p, q )  ((ps4mem_v16)(PS4MEM_LD( p ) == PS4MEM_LD( q )))

/* (goes on to the next bytes only when the ones before are the same: a program that gives a size past the end of its
 * memory, and counts on a difference before that, gets away with it here nearly as it does on Windows) */
PS4MEM_FUNC int ps4_fast_memcmp( const void *ptr1, const void *ptr2, size_t n )
{
    const unsigned char *p = ptr1, *q = ptr2;
    unsigned long long x, y;
    unsigned int m;
    size_t i;

    if (n >= 16)
    {
        const size_t last = n - 16;

        for (i = 0; i < last; i += 16)
            if ((m = __builtin_ia32_pmovmskb128( PS4MEM_EQ( p + i, q + i ) ) ^ 0xffff)) goto differs;
        i = last;
        if (!(m = __builtin_ia32_pmovmskb128( PS4MEM_EQ( p + i, q + i ) ) ^ 0xffff)) return 0;
    differs:
        i += __builtin_ctz( m );
        return p[i] > q[i] ? 1 : -1;
    }
    if (n >= 8)
    {
        x = *(const ps4mem_u64 *)p;
        y = *(const ps4mem_u64 *)q;
        if (x == y)
        {
            x = *(const ps4mem_u64 *)(p + n - 8);
            y = *(const ps4mem_u64 *)(q + n - 8);
        }
    }
    else if (n >= 4)
    {
        x = *(const ps4mem_u32 *)p;
        y = *(const ps4mem_u32 *)q;
        if (x == y)
        {
            x = *(const ps4mem_u32 *)(p + n - 4);
            y = *(const ps4mem_u32 *)(q + n - 4);
        }
    }
    else
    {
        for (i = 0; i < n; i++) if (p[i] != q[i]) return p[i] > q[i] ? 1 : -1;
        return 0;
    }
    if (x == y) return 0;
    return __builtin_bswap64( x ) > __builtin_bswap64( y ) ? 1 : -1;
}

#endif  /* x86 */

#endif  /* __WINE_PS4_FASTMEM_H */
