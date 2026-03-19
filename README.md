# Memory Allocator & Garbage Collector in C

A custom memory allocator built from scratch in C, featuring a first-fit allocation strategy, block splitting, forward and backward coalescing, and a mark-and-sweep garbage collector with deep recursive pointer tracing.

---

## Project Structure

```
memory-allocator/
├── src/
│   └── main.c      # All source code
├── Makefile
└── README.md
```

---

## How to Build and Run

**Requirements:** GCC or Clang, Make — standard on Linux and macOS.

```bash
make        # compile
./main      # run
make clean  # remove the binary
```

Or without Make:

```bash
gcc -Wall -Wextra -std=c11 src/main.c -o main
./main
```

---

## How It Works

### Memory Layout

Every allocation is stored as a `Block` header immediately followed by the usable payload:

```
[ Block header (24 bytes) ][ payload (n bytes) ][ Block header ][ payload ] ...
```

The `Block` struct tracks four fields:

```c
typedef struct Block {
    size_t       size;    // size of the payload in bytes
    int          isFree;  // 1 = available, 0 = in use
    int          marked;  // used by the GC during mark phase
    struct Block *next;   // pointer to the next block in the list
} Block;
```

All blocks form a singly linked list starting at `head`. The allocator walks this list to find free space, split blocks, and coalesce neighbours.

### Heap Arena

Instead of `sbrk()` (which is deprecated and unreliable on modern systems), the allocator uses a 64 KiB static pool:

```c
static char  pool[POOL_SIZE];
static char *pool_ptr = pool;
```

`pool_sbrk(n)` advances `pool_ptr` by `n` bytes and returns the old position — the same interface as `sbrk`, fully portable across platforms.

---

## Core Allocator

### `my_malloc(size)`

1. Returns `NULL` immediately for `size == 0`.
2. Aligns the requested size to the nearest 8-byte boundary using `ALIGN(x)`.
3. On the very first call (`head == NULL`), carves a block directly from the pool and sets it as the head.
4. On subsequent calls, searches the list once with `find_free_block()`. If nothing fits, triggers a GC cycle and searches again.
5. If a suitable free block is found, it is optionally split (if large enough to hold a new header plus at least 8 bytes of leftover), marked as used, and its payload address is returned.
6. If no free block exists even after GC, a new block is carved from the pool and appended to the list.

### `free_my_malloc(ptr)`

1. Recovers the `Block` header by stepping one `Block` back from `ptr`.
2. Guards against double-free: if the block is already free, returns immediately.
3. Sets `isFree = 1` and runs **forward coalesce** — merges the block with any immediately following free blocks by absorbing them into the current block's size.
4. Runs **backward coalesce** — walks the list from `head` to find the direct predecessor. If that predecessor is also free, it is merged with the current block.

### `my_realloc(ptr, new_size)`

Handles three cases:

**Shrink** — if the block is already large enough, it is split in-place. The tail becomes a new free block.

**Grow in-place** — if the block immediately following is free and the combined size is sufficient, the two are coalesced. No copy needed.

**Grow by moving** — a new block is allocated, the payload is copied with `memcpy`, and the old block is freed. Before calling `my_malloc` internally, `ptr` is temporarily registered as a GC root so an in-malloc GC cycle cannot sweep the source buffer mid-copy.

### Block Splitting

When a free block is larger than needed, it is divided into two:

```
Before:  [ header | size=200 | free ]
After:   [ header | size=100 | used ][ header | size=76 | free ]
          ^--- returned to caller       ^--- 200 - 100 - 24 (header)
```

Splitting only happens when the leftover is large enough to hold a full header (24 bytes) plus at least 8 bytes of payload.

### Coalescing

Prevents heap fragmentation by merging adjacent free blocks:

```
Before:  [used|200]  [free|104]  [free|56]
After:   [used|200]  [free|184]          <- 104 + 24 (header) + 56
```

`coalesce()` walks forward through `block->next` as long as the next block is free, absorbing each one.

---

## Garbage Collector

The GC uses the **mark-and-sweep** algorithm, driven by a manual root set.

### Root Set

Any heap pointer that must survive a GC cycle must be registered before the next allocation:

```c
int *p = my_malloc(64);
add_root(p);      // register as a root

// ... later, when done with p:
remove_root(p);
free_my_malloc(p);
```

This mirrors how production GC runtimes require the root set to be accurate at every allocation point. If a pointer is not in the root set when GC fires, its block is treated as garbage and reclaimed.

### `mark()` — Phase 1

Calls `mark_block()` on every pointer currently in the root set.

### `mark_block(block)` — Deep Recursive Trace

This is the core of the GC. For each root block:

1. Sets `block->marked = 1`.
2. Reads the block's payload word-by-word (8 bytes at a time on 64-bit systems).
3. For each word, checks whether its value matches the exact payload start address `(block + 1)` of any live heap block.
4. If a match is found, calls `mark_block()` recursively on that block.

This means an object that holds a pointer to another heap object will keep that object alive, even if the inner object is not a direct root:

```c
void **g = my_malloc(sizeof(void *));  add_root(g);
int   *h = my_malloc(64);              // NOT a direct root
*g = h;   // h is reachable through g

mark();   // marks g, then traces g's payload, finds h, marks h too
sweep();  // both g and h survive
```

Exact-start address matching (`candidate == (void *)(curr + 1)`) is used deliberately — `my_malloc` always returns `(block + 1)`, so any genuine heap pointer will equal the payload start exactly. Matching interior offsets would risk treating uninitialised integer data as pointers.

### `sweep()` — Phase 2

Walks every block in the list:

- If `isFree == 0` and `marked == 0` → unreachable. Sets `isFree = 1` (reclaims it).
- If `isFree == 0` and `marked == 1` → reachable. Clears the mark for the next GC cycle.
- If `isFree == 1` → runs `coalesce()` to merge with any following free blocks.

The next pointer is snapshotted **before** `coalesce()` runs, because `coalesce()` rewrites `curr->next` to skip over merged blocks — using `curr->next` afterward would jump past unvisited nodes.

---

## Expected Output

```
=== [1] Allocating a=200, b=100, c=50 ===
  Heap:  [used | size=200 ]  [used | size=104 ]  [used | size=56  ]

=== [2] Freeing b ===
  Heap:  [used | size=200 ]  [free | size=104 ]  [used | size=56  ]

=== [3] Realloc c: 50 -> 120  (copy + backward coalesce) ===
  Heap:  [used | size=200 ]  [free | size=184 ]  [used | size=120 ]

=== [4] Realloc a: 200 -> 100  (shrink — splits block) ===
  Heap:  [used | size=104 ]  [free | size=72  ]  [free | size=184 ]  [used | size=120 ]

=== [5] Allocating d=80  (reuses split-off free block) ===
  Heap:  [used | size=104 ]  [free | size=72  ]  [used | size=80  ]  [free | size=80  ]  [used | size=120 ]

=== [6] GC: e is rooted, f is NOT rooted ===
  Before GC:
  Heap:  [used | size=104 ]  [used | size=72  ]  [used | size=80  ]  [used | size=80  ]  [used | size=120 ]
  After  GC  (f collected, all rooted blocks survive):
  Heap:  [used | size=104 ]  [used | size=72  ]  [used | size=80  ]  [free | size=80  ]  [used | size=120 ]

=== [7] Deep-pointer GC: root g stores pointer to h ===
  (h is NOT a direct root — reachable only through g's payload)
  Before GC:
  Heap:  [used | size=104 ]  [used | size=72  ]  [used | size=80  ]  [used | size=8   ]  [free | size=48  ]  [used | size=120 ]  [used | size=64  ]
  After  GC  (both g and h survive via deep mark):
  Heap:  [used | size=104 ]  [used | size=72  ]  [used | size=80  ]  [used | size=8   ]  [free | size=48  ]  [used | size=120 ]  [used | size=64  ]

=== [8] Freeing all remaining live blocks ===
  Heap:  [free | size=640 ]
```

**Note on sizes:** Requested sizes are rounded up to the nearest 8-byte boundary — for example `my_malloc(100)` produces a block of size 104. The final `[free | size=640]` confirms that every byte of the 640 bytes allocated across all blocks (payload + headers) has been correctly returned and coalesced into one contiguous free region.

---

## Key Concepts Summary

| Concept | Description |
|---|---|
| First-fit | The allocator returns the first free block that is large enough |
| Block splitting | Oversized free blocks are divided so the tail remains usable |
| Forward coalesce | A freed block absorbs any immediately following free blocks |
| Backward coalesce | The predecessor of a freed block merges with it if also free |
| Mark phase | Recursively traces all pointers reachable from the root set |
| Sweep phase | Any block not marked is reclaimed; all marks are then cleared |
| Root discipline | Every live pointer must be registered before any `my_malloc` call |
| Double-free guard | `free_my_malloc` silently ignores already-free blocks |