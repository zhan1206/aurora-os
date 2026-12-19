/*
 * rbtree.h - Red-Black Tree for scheduler vruntime ordering
 *
 * Implements a standard (CLRS) red-black tree keyed by uint64_t.  It is NOT a
 * left-leaning red-black tree (FIXED (v4.13.0): P3 #9 — the old header claimed
 * LLRB, but the rotations/colours follow plain CLRS rules)
 * (vruntime). Used by the scheduler to find the task with the smallest
 * virtual runtime in O(log n) time.
 *
 * Nodes are embedded in task_struct — no separate allocation needed.
 */
#ifndef RBTREE_H
#define RBTREE_H

#include <stdint.h>

/* FIXED (v4.3.7): BUG-1B — container_of and offsetof for RB tree to task_struct */
/* FIXED (v4.5.1): P4-WARN — guard offsetof so <stddef.h> can define it
 * first; the unguarded redefinition warned on every translation unit. */
#ifndef offsetof
#define offsetof(type, member) ((size_t)&((type *)0)->member)
#endif
#define container_of(ptr, type, member) \
    ((type *)((char *)(ptr) - offsetof(type, member)))

#define RB_RED   0
#define RB_BLACK 1

struct rb_node {
    int             rb_color;   /* RB_RED or RB_BLACK */
    struct rb_node *parent;
    struct rb_node *left;
    struct rb_node *right;
    uint64_t        key;        /* vruntime */
};

struct rb_root {
    struct rb_node *root;
};

void rb_init(struct rb_root *root);
void rb_insert(struct rb_root *root, struct rb_node *node);
void rb_erase(struct rb_root *root, struct rb_node *node);
struct rb_node *rb_find(struct rb_root *root, uint64_t key);
struct rb_node *rb_find_min(struct rb_root *root);
struct rb_node *rb_first(struct rb_root *root);
struct rb_node *rb_next(struct rb_node *node);
/* FIXED (v4.3.9): RUN-02 — vruntime tiebreaker for scheduler */
int rb_compare_vruntime(struct rb_node *a, struct rb_node *b);

#endif /* RBTREE_H */