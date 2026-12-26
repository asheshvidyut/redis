/* zradix.h - Array Block Trie (ABT) for sorted sets.
 *
 * This implements a radix tree variant where child lookup is O(1) via 256-entry
 * blocks.  Instead of every node owning a child pointer array, only internal
 * nodes allocate a 256-entry "child block" in a flat pool.  Leaf nodes (those
 * with no children) carry blockID = INVALID_BLOCK and consume zero child
 * storage.
 *
 * Layout:
 *   - All nodes live in a contiguous vector (nodes[]).
 *   - All child entries live in a contiguous uint32_t pool (childPool[]).
 *   - A block occupies 256 consecutive entries in childPool, and a node's
 *     blockID is used with (blockID << 8) + label to index directly into the
 *     pool, giving a single array lookup per child access — no hashing, no
 *     binary search, no pointer chasing.
 *
 * Beyond a vanilla radix tree, every node tracks:
 *   - minLeaf / maxLeaf: the smallest/largest leaf in its subtree (O(1) min/max)
 *   - leavesInSubtree:   number of leaves under the node (rank / index lookups)
 * and all leaves are stitched into a sorted doubly linked list (next/prev),
 * giving O(k) in-order and reverse iteration once a start leaf is located.
 *
 * It is wired into the sorted set as an alternative to the skiplist, enabled
 * at runtime via the REDIS_ZSET_RADIX environment variable, so it can be
 * benchmarked head to head against the skiplist for ZADD / ZRANGE / ZREVRANGE.
 *
 * Keys handed to the tree are produced by zradixEncodeKey(): an 8 byte
 * order-preserving encoding of the score followed by the raw member bytes, so
 * that the lexicographic byte ordering of the tree matches the (score, member)
 * ordering of a Redis sorted set.
 */
#ifndef ZRADIX_H
#define ZRADIX_H

#include <stddef.h>
#include <stdint.h>
#include "sds.h"

/* Sentinel values. */
#define ZRADIX_INVALID_BLOCK UINT32_MAX
#define ZRADIX_INVALID_NODE  UINT32_MAX

/* A leaf stores one (member, score) pair. 'score' is intentionally the first
 * field so that code reading ((zskiplistNode*)dictGetKey(de))->score (e.g.
 * zsetScore) keeps working when the dict stores a zradixLeaf* instead.
 *
 * The member sds is embedded in the same allocation as the leaf (it points just
 * past this struct, like a skiplist node embeds its element), so a leaf is a
 * single allocation and 'member' must not be freed separately. */
typedef struct zradixLeaf {
    double score;
    struct zradixLeaf *next;   /* next leaf in ascending order, or NULL */
    struct zradixLeaf *prev;   /* previous leaf in ascending order, or NULL */
    sds member;                /* embedded sds (points into this allocation) */
} zradixLeaf;

/* ABT node.  Stored in a contiguous vector inside zradix.  Children are not
 * pointer-based: blockID indexes into a flat child pool where each block is
 * 256 uint32_t entries (one per possible byte label). */
typedef struct zradixNode {
    zradixLeaf *leaf;          /* leaf stored exactly at this node, or NULL */
    zradixLeaf *minLeaf;       /* smallest leaf in subtree */
    zradixLeaf *maxLeaf;       /* largest leaf in subtree */
<<<<<<< HEAD
    uint32_t leavesInSubtree;  /* number of leaves under this node */
    uint16_t numedges;         /* number of children */
    uint16_t prefixlen;
    union {
        unsigned char *ptr;
        unsigned char buf[16];
    } prefix;
    union {
        struct zradixNode *inline_edges[2];
        struct zradixNode **ext_edges;
    } edges;
=======
    long leavesInSubtree;      /* number of leaves under this node */
    unsigned char *prefix;     /* owned prefix bytes (NULL/len 0 for root) */
    int prefixlen;
    uint32_t blockID;          /* index into childPool (INVALID_BLOCK = leaf) */
    int numedges;              /* cached count of non-INVALID children */
>>>>>>> 9fa653708 (fixes)
} zradixNode;

typedef struct zradix {
    /* Node storage: nodes[0] is always the root. */
    zradixNode *nodes;
    uint32_t nodeCount;
    uint32_t nodeCapacity;

    /* Flat child pool: childPool[(blockID << 8) + label] = child node index.
     * Each block is 256 consecutive uint32_t entries. */
    uint32_t *childPool;
    uint32_t blockCount;
    uint32_t blockCapacity;    /* in blocks (pool size = blockCapacity * 256) */

    unsigned long size;        /* number of leaves in the tree */
} zradix;

/* Returns non-zero when the radix-backed zset is enabled via the
 * REDIS_ZSET_RADIX environment variable. The value is cached after the first
 * call, so toggling the variable at runtime has no effect. */
int zsetRadixEnabled(void);

zradix *zradixNew(void);
void zradixFree(zradix *t);

/* Allocate a leaf with the member bytes copied into the same allocation. */
zradixLeaf *zradixNewLeaf(const char *member, size_t mlen, double score);

/* Insert an existing leaf at the given key. The caller guarantees the key is
 * not already present (uniqueness is enforced by the companion dict). Returns
 * 1 when a leaf was added. */
int zradixInsert(zradix *t, const unsigned char *k, int klen, zradixLeaf *leaf);

/* Remove the key from the tree structure and return its leaf WITHOUT freeing
 * the leaf or its member (so it can be re-inserted under a new key). Returns
 * NULL when the key is absent. */
zradixLeaf *zradixDetach(zradix *t, const unsigned char *k, int klen);

/* Return the leaf at the given 0-based ascending index, or NULL if out of
 * range. */
zradixLeaf *zradixLeafAtIndex(zradix *t, unsigned long idx);

/* O(1) access to the smallest / largest leaf in the entire tree. */
zradixLeaf *zradixMinLeaf(zradix *t);
zradixLeaf *zradixMaxLeaf(zradix *t);

/* Total heap bytes used by the tree (nodes, child pool, prefixes, leaves and
 * their member strings), for MEMORY USAGE / introspection. */
size_t zradixAllocSize(zradix *t);

/* Encode (score, member) into a lexicographically sortable key written into
 * 'buf', which must have room for 8 + mlen bytes. Returns the key length. */
int zradixEncodeKey(unsigned char *buf, double score, const char *member, size_t mlen);

#endif /* ZRADIX_H */
