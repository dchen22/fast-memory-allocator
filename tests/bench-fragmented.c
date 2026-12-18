#define _POSIX_C_SOURCE 199309L

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include "tlsf.h"

/*
 * Many free blocks are too small for the request. One free block is large
 * enough. Live spacers between them stop the blocks from merging.
 *
 * glibc malloc walks the too-small blocks. tlsf_malloc jumps to the size
 * class that can satisfy the request.
 *
 * The blocks are larger than glibc's per-size cache (about 1KB), so the
 * walk is not skipped by that cache.
 */

enum {
    N_SMALL = 150,
    SMALL = 2048,
    BIG = 8192,
    SPACER = 64,
    REQUEST = 4096,
    WARMUP = 20,
    ITERS = 2000
};

struct Heap {
    void *(*alloc)(size_t n);
    void (*release)(void *p);
};

static void *tlsf_alloc(size_t n)
{
    return tlsf_malloc((uint32_t)n);
}

static uint64_t elapsed_ns(struct timespec start, struct timespec end)
{
    return (uint64_t)(end.tv_sec - start.tv_sec) * 1000000000ull
        + (uint64_t)(end.tv_nsec - start.tv_nsec);
}

static int refill(struct Heap *heap, void **holes)
{
    for (int i = 0; i < N_SMALL + 1; i++)
    {
        size_t n = (i == N_SMALL) ? (size_t)BIG : (size_t)SMALL;
        holes[i] = heap->alloc(n);
        if (NULL == holes[i])
        {
            return -1;
        }
    }
    return 0;
}

/* Free small holes first, so the one large hole is last in the free list. */
static void free_holes(struct Heap *heap, void **holes)
{
    for (int i = 0; i < N_SMALL + 1; i++)
    {
        heap->release(holes[i]);
    }
}

static int bench(const char *name, struct Heap heap, uint64_t *ns_per_op)
{
    void *spacers[N_SMALL + 1];
    void *holes[N_SMALL + 1];

    for (int i = 0; i < N_SMALL + 1; i++)
    {
        size_t n = (i == N_SMALL) ? (size_t)BIG : (size_t)SMALL;
        spacers[i] = heap.alloc(SPACER);
        holes[i] = heap.alloc(n);
        if (NULL == spacers[i] || NULL == holes[i])
        {
            fprintf(stderr, "%s: setup failed\n", name);
            return -1;
        }
    }

    for (int i = 0; i < WARMUP; i++)
    {
        free_holes(&heap, holes);
        void *p = heap.alloc(REQUEST);
        if (NULL == p)
        {
            fprintf(stderr, "%s: warmup alloc failed\n", name);
            return -1;
        }
        heap.release(p);
        if (0 != refill(&heap, holes))
        {
            fprintf(stderr, "%s: warmup refill failed\n", name);
            return -1;
        }
    }

    uint64_t total = 0;
    for (int i = 0; i < ITERS; i++)
    {
        struct timespec start, end;

        free_holes(&heap, holes);
        clock_gettime(CLOCK_MONOTONIC, &start);
        void *p = heap.alloc(REQUEST);
        clock_gettime(CLOCK_MONOTONIC, &end);
        if (NULL == p)
        {
            fprintf(stderr, "%s: alloc failed\n", name);
            return -1;
        }
        total += elapsed_ns(start, end);
        heap.release(p);
        if (0 != refill(&heap, holes))
        {
            fprintf(stderr, "%s: refill failed\n", name);
            return -1;
        }
    }

    *ns_per_op = total / (uint64_t)ITERS;
    printf("%-12s %6llu ns/op\n", name, (unsigned long long)*ns_per_op);
    (void)spacers;
    return 0;
}

int main(void)
{
    uint64_t tlsf_ns = 0;
    uint64_t libc_ns = 0;
    struct Heap tlsf_heap = { tlsf_alloc, tlsf_free };
    struct Heap libc_heap = { malloc, free };

    printf("Request %d bytes.\n", REQUEST);
    printf("%d free blocks of %d bytes, then one free block of %d bytes.\n",
        N_SMALL, SMALL, BIG);
    printf("A live %d-byte block sits between each of them.\n\n", SPACER);

    if (0 != tlsf_init() || 0 != bench("tlsf_malloc", tlsf_heap, &tlsf_ns))
    {
        return 1;
    }
    if (0 != bench("malloc", libc_heap, &libc_ns))
    {
        return 1;
    }

    if (tlsf_ns < libc_ns)
    {
        printf("\ntlsf_malloc is %.1fx faster\n",
            (double)libc_ns / (double)tlsf_ns);
        return 0;
    }

    printf("\ntlsf_malloc is slower (%.1fx)\n",
        (double)tlsf_ns / (double)libc_ns);
    return 1;
}
