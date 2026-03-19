#define _DEFAULT_SOURCE
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define MAX_ROOTS  100
#define POOL_SIZE  (1024 * 64)   /* 64 KiB static heap arena              */
#define ALIGN(x)   (((x) + 7) & ~7)

void  mark();
void  sweep();

typedef struct Block {
    size_t       size;
    int          isFree;
    int          marked;
    struct Block *next;
} Block;

void  free_my_malloc(void *ptr);
void  mark_block(Block *block);
void *my_malloc(size_t size);
void *my_realloc(void *ptr, size_t new_size);

/* ── Static heap arena ───────────────────────────────────────────────────── *
 * Replaces sbrk() with a portable static pool. sbrk is deprecated on       *
 * modern systems and behaves inconsistently across toolchains. To restore   *
 * OS-managed heap, swap every pool_sbrk call back to sbrk.                 *
 * ─────────────────────────────────────────────────────────────────────────── */
static char  pool[POOL_SIZE];
static char *pool_ptr = pool;

static void *pool_sbrk(size_t bytes) {
    if (pool_ptr + bytes > pool + POOL_SIZE) return (void *)-1;
    void *p  = pool_ptr;
    pool_ptr += bytes;
    return p;
}

/* ── Head of the block list ──────────────────────────────────────────────── */
Block *head = NULL;

/* ── GC roots ────────────────────────────────────────────────────────────── */
void *roots[MAX_ROOTS];
int   root_count = 0;

void add_root(void *ptr)    { roots[root_count++] = ptr; }
void clear_roots()          { root_count = 0; }

void remove_root(void *ptr) {
    for (int i = 0; i < root_count; i++) {
        if (roots[i] == ptr) {
            roots[i] = roots[--root_count];
            return;
        }
    }
}

/* ── UTILS ───────────────────────────────────────────────────────────────── */
Block *request_space(size_t size) {
    Block *block = pool_sbrk(0);
    void  *req   = pool_sbrk(sizeof(Block) + size);
    if (req == (void *)-1) return NULL;
    block->size   = size;
    block->isFree = 0;
    block->marked = 0;
    block->next   = NULL;
    return block;
}

Block *find_free_block(size_t size) {
    Block *curr = head;
    while (curr != NULL) {
        if (curr->isFree == 1 && curr->size >= size) return curr;
        curr = curr->next;
    }
    return NULL;
}

/* Initialise marked=0 on the new split block so it starts clean. */
void block_splitting(Block *block, size_t size) {
    Block *new_block = (Block *)((char *)(block + 1) + size);
    new_block->size   = block->size - size - sizeof(Block);
    new_block->next   = block->next;
    new_block->isFree = 1;
    new_block->marked = 0;
    block->size = size;
    block->next = new_block;
}

void coalesce(Block *block) {
    while (block->next && block->next->isFree) {
        block->size += sizeof(Block) + block->next->size;
        block->next  = block->next->next;
    }
}

/* ── MALLOC ──────────────────────────────────────────────────────────────── *
 *                                                                            *
 * FIX 1 — Corrected control flow:                                            *
 *   The original called find_free_block() up to three times per call,       *
 *   discarded the first result, and ran GC while head was NULL. Rewritten   *
 *   so the first allocation is its own path, find_free_block is called      *
 *   exactly once, GC fires only on a miss with a single retry, and the      *
 *   found block is always used directly.                                     *
 *                                                                            *
 * FIX 4 — size == 0 guard:                                                  *
 *   size_t is unsigned; the original `size <= 0` is always false for a      *
 *   zero-valued unsigned argument. Changed to `size == 0`.                  *
 *                                                                            *
 * ─────────────────────────────────────────────────────────────────────────── */
void *my_malloc(size_t size) {
    if (size == 0) return NULL;   /* FIX 4 */

    size = ALIGN(size);

    /* FIX 1: Handle the very first allocation before the list exists. */
    if (head == NULL) {
        Block *block = request_space(size);
        if (block == NULL) return NULL;
        head = block;
        return (block + 1);
    }

    /* FIX 1: One search; on miss run GC and retry once — result is kept. */
    Block *block = find_free_block(size);
    if (block == NULL) {
        mark();
        sweep();
        block = find_free_block(size);
    }

    if (block != NULL) {
        if (block->size >= size + sizeof(Block) + 8)
            block_splitting(block, size);
        block->isFree = 0;
        return (block + 1);
    }

    /* No free block even after GC — extend the arena. */
    Block *curr = head;
    while (curr->next != NULL) curr = curr->next;
    block = request_space(size);
    if (block == NULL) return NULL;
    curr->next = block;
    return (block + 1);
}

/* ── REALLOC ─────────────────────────────────────────────────────────────── *
 *                                                                            *
 * The "allocate fresh + copy" path temporarily registers ptr as a GC root   *
 * before calling my_malloc. Without this, a GC cycle triggered inside       *
 * my_malloc would see ptr as unreachable and sweep it, corrupting the       *
 * memcpy source and leaving a dangling pointer in the caller.               *
 *                                                                            *
 * ─────────────────────────────────────────────────────────────────────────── */
void *my_realloc(void *ptr, size_t new_size) {
    if (ptr == NULL)     return my_malloc(new_size);
    if (new_size == 0) { free_my_malloc(ptr); return NULL; }

    Block *block = (Block *)ptr - 1;
    new_size = ALIGN(new_size);

    /* Shrink in-place */
    if (block->size >= new_size) {
        if (block->size >= new_size + sizeof(Block) + 8)
            block_splitting(block, new_size);
        return ptr;
    }

    /* Grow by absorbing the next free block if large enough */
    Block *nextBlock = block->next;
    if (nextBlock && nextBlock->isFree == 1 &&
        block->size + sizeof(Block) + nextBlock->size >= new_size) {
        coalesce(block);
        if (block->size >= new_size + sizeof(Block) + 8)
            block_splitting(block, new_size);
        return ptr;
    }

    /* Allocate fresh, copy, release old.
       Pin ptr as a root so an in-malloc GC cycle cannot sweep it first.    */
    add_root(ptr);
    void *new_ptr = my_malloc(new_size);
    remove_root(ptr);
    if (!new_ptr) return NULL;

    size_t copy_size = block->size < new_size ? block->size : new_size;
    memcpy(new_ptr, ptr, copy_size);
    free_my_malloc(ptr);
    return new_ptr;
}

/* ── FREE ────────────────────────────────────────────────────────────────── *
 *                                                                            *
 * FIX 3 — Correct backward coalesce + double-free guard:                    *
 *   The original walked to the predecessor then checked `curr != NULL`      *
 *   (always true) instead of `curr->next == block`, allowing it to          *
 *   coalesce non-adjacent blocks. Fixed with an explicit predecessor check. *
 *   Also added an isFree guard: freeing a GC-collected pointer is a safe    *
 *   no-op instead of a heap corruption.                                      *
 *                                                                            *
 * ─────────────────────────────────────────────────────────────────────────── */
void free_my_malloc(void *ptr) {
    if (ptr == NULL) return;

    Block *block = (Block *)ptr - 1;

    /* FIX 3: block may already be free (GC-collected or double-free). */
    if (block->isFree) return;

    block->isFree = 1;
    coalesce(block);    /* forward coalesce */

    if (head == block) return;   /* no predecessor when block is the head */

    Block *curr = head;
    while (curr->next != NULL && curr->next != block)
        curr = curr->next;

    /* FIX 3: only coalesce when curr is the TRUE direct predecessor AND free */
    if (curr->next == block && curr->isFree == 1)
        coalesce(curr);
}

/* ── GARBAGE COLLECTOR ───────────────────────────────────────────────────── *
 *                                                                            *
 * FIX 2 — Deep recursive mark:                                               *
 *   The original mark() set marked=1 only on root objects themselves.       *
 *   Objects reachable only through other heap objects were invisible to the  *
 *   marker and got incorrectly swept. mark_block() scans each block's       *
 *   payload word-by-word and recursively marks any live block whose exact   *
 *   payload address appears there. Exact-start matching is used because     *
 *   my_malloc always returns (block+1); matching interior offsets would     *
 *   follow uninitialised data and cause false recursion.                     *
 *                                                                            *
 * ─────────────────────────────────────────────────────────────────────────── */
void mark_block(Block *block) {
    if (block == NULL || block->isFree || block->marked) return;
    block->marked = 1;

    char  *payload   = (char *)(block + 1);
    size_t num_words = block->size / sizeof(void *);

    for (size_t i = 0; i < num_words; i++) {
        void *candidate;
        memcpy(&candidate, payload + i * sizeof(void *), sizeof(void *));

        Block *curr = head;
        while (curr != NULL) {
            if (candidate == (void *)(curr + 1) && curr->isFree == 0) {
                mark_block(curr);   /* recursively mark referenced block */
                break;
            }
            curr = curr->next;
        }
    }
}

void mark() {
    for (int i = 0; i < root_count; i++) {
        if (roots[i] == NULL) continue;
        mark_block((Block *)roots[i] - 1);   /* FIX 2: deep recursive mark */
    }
}

/* FIX 5 — sweep() iterator safety:                                           *
 *   The original used `curr = curr->next` after coalesce(curr), but         *
 *   coalesce rewrites curr->next to skip merged blocks, causing the         *
 *   iterator to jump past unvisited nodes. Fixed by snapshotting next       *
 *   before coalesce runs.                                                    */
void sweep() {
    Block *curr = head;
    while (curr) {
        Block *next = curr->next;          /* FIX 5: snapshot before coalesce */
        if (curr->isFree == 0) {
            if (curr->marked == 0) curr->isFree = 1;   /* unreachable → collect */
            else                   curr->marked = 0;   /* reachable   → reset   */
        }
        if (curr->isFree == 1) coalesce(curr);
        curr = next;                       /* FIX 5: use snapshot             */
    }
}

/* ── Diagnostics ─────────────────────────────────────────────────────────── */
void print_heap() {
    Block *curr = head;
    printf("  Heap:");
    while (curr) {
        printf("  [%s | size=%-4zu]", curr->isFree ? "free" : "used", curr->size);
        curr = curr->next;
    }
    printf("\n");
}

/* ── main ────────────────────────────────────────────────────────────────── *
 *                                                                            *
 * Root discipline:                                                           *
 *   Every heap pointer that must survive across a my_malloc() call must be  *
 *   registered with add_root() beforehand. my_malloc() may trigger a GC    *
 *   cycle when no free block is available, and any unregistered pointer     *
 *   will be treated as garbage and swept. This mirrors how production GC    *
 *   runtimes require the root set to be accurate at every safe point.       *
 *                                                                            *
 * ─────────────────────────────────────────────────────────────────────────── */
int main() {

    /* ── [1] Basic allocation ─────────────────────────────────────────────
       Each pointer is rooted immediately so subsequent malloc calls cannot
       GC-collect it before we are done with it.                             */
    printf("=== [1] Allocating a=200, b=100, c=50 ===\n");
    int *a = my_malloc(200);  add_root(a);
    int *b = my_malloc(100);  add_root(b);
    int *c = my_malloc(50);   add_root(c);
    print_heap();

    /* ── [2] Free b manually ──────────────────────────────────────────────
       Remove b from the root set, then release it.
       b sits between a and c in the arena, so neither forward nor backward
       coalesce finds a neighbouring free block — b stays isolated.          */
    printf("\n=== [2] Freeing b ===\n");
    remove_root(b);
    free_my_malloc(b);
    b = NULL;
    print_heap();

    /* ── [3] Realloc c: grow by absorbing freed b ─────────────────────────
       Arena order is a → b(freed) → c. c->next is NULL (c is last), so
       the forward-coalesce path does not apply. my_realloc falls through
       to the fresh-allocation path: allocates a new 120-byte block, copies,
       then frees old c — which backward-coalesces with freed b, merging
       them into one larger free block.                                       */
    printf("\n=== [3] Realloc c: 50 -> 120  (copy + backward coalesce) ===\n");
    remove_root(c);
    c = my_realloc(c, 120);
    add_root(c);
    print_heap();

    /* ── [4] Realloc a: shrink in-place ──────────────────────────────────
       a shrinks from 200 to 104; the tail bytes are split into a new free
       block inserted between a and the coalesced b+c free region.           */
    printf("\n=== [4] Realloc a: 200 -> 100  (shrink — splits block) ===\n");
    remove_root(a);
    a = my_realloc(a, 100);
    add_root(a);
    print_heap();

    /* ── [5] Alloc d — reuses part of the split-off free block ───────────  */
    printf("\n=== [5] Allocating d=80  (reuses split-off free block) ===\n");
    int *d = my_malloc(80);  add_root(d);
    print_heap();

    /* ── [6] GC: rooted (e) vs unrooted (f) ──────────────────────────────
       e is registered as a root; f is deliberately left unrooted.
       After mark/sweep: e and all other rooted blocks survive; f is
       reclaimed and its memory coalesces into the adjacent free block.      */
    printf("\n=== [6] GC: e is rooted, f is NOT rooted ===\n");
    int *e = my_malloc(64);  add_root(e);
    int *f = my_malloc(64);  (void)f;   /* intentionally NOT rooted */
    printf("  Before GC:\n");
    print_heap();
    mark();
    sweep();
    printf("  After  GC  (f collected, all rooted blocks survive):\n");
    print_heap();
    /* f's memory was reclaimed by GC — do not pass it to free_my_malloc  */

    /* ── [7] Deep-pointer GC (exercises FIX 2) ───────────────────────────
       g is the only new root. h is NOT added to the root set — it is
       only reachable through g's payload (stored as *g = h).
       Before FIX 2: h is unmarked → swept, leaving g with a dangling ptr.
       After  FIX 2: mark_block(g) scans g's payload, finds h's address,
       and recursively marks h — both g and h survive the cycle.            */
    printf("\n=== [7] Deep-pointer GC: root g stores pointer to h ===\n");
    printf("  (h is NOT a direct root — reachable only through g's payload)\n");
    void **g = my_malloc(sizeof(void *));  add_root(g);
    int   *h = my_malloc(64);              /* NOT rooted directly */
    *g = h;
    printf("  Before GC:\n");
    print_heap();
    mark();
    sweep();
    printf("  After  GC  (both g and h survive via deep mark):\n");
    print_heap();

    /* ── [8] Free all remaining live blocks ──────────────────────────────
       Every live pointer is deregistered and released. The double-free
       guard (FIX 3) ensures passing any already-GC-collected pointer would
       be a silent no-op rather than heap corruption. The heap returns to
       a single contiguous free block.                                       */
    printf("\n=== [8] Freeing all remaining live blocks ===\n");
    remove_root(a); free_my_malloc(a);
    remove_root(c); free_my_malloc(c);
    remove_root(d); free_my_malloc(d);
    remove_root(e); free_my_malloc(e);
    remove_root(g); free_my_malloc(g);
                    free_my_malloc(h);
    print_heap();

    return 0;
}