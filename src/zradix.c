/* zradix.c - Array Block Trie (ABT) for sorted sets.
 *
 * See zradix.h for an overview.  This implements a radix tree where nodes are
 * stored in a contiguous vector and children are looked up via a flat child pool
 * with 256-entry blocks.  Child lookup is O(1) — a single array index computed
 * as (blockID << 8) + label.  Blocks are allocated lazily: only nodes that
 * actually have children pay for a 256-entry block.
 *
 * The structural algorithms (split on insert, merge on delete) and the
 * link/min/max/count bookkeeping in computeLinks() are ported from the original
 * pointer-based implementation, with node pointers replaced by uint32_t indices
 * throughout.
 */
#include <string.h>
#include <stdint.h>
#include <stdlib.h>

#include "zradix.h"
#include "zmalloc.h"

/* --------------------------------------------------------------------------
 * Small helpers
 * -------------------------------------------------------------------------- */

/* Initial capacities for the node and block vectors. */
#define INITIAL_NODE_CAP  64
#define INITIAL_BLOCK_CAP 16

/* Shorthand for the root node index. */
#define ROOT 0

int zsetRadixEnabled(void) {
    static int cached = -1;
    if (cached == -1) {
        const char *e = getenv("REDIS_ZSET_RADIX");
        cached = (e != NULL && atoi(e) != 0) ? 1 : 0;
    }
    return cached;
}

int zradixEncodeKey(unsigned char *buf, double score, const char *member, size_t mlen) {
    uint64_t u;
    memcpy(&u, &score, sizeof(u));
    /* Flip bits so that the big-endian byte sequence sorts in the same order
     * as the IEEE-754 double values, negatives included. */
    if (u & 0x8000000000000000ULL)
        u = ~u;                       /* negative: invert everything */
    else
        u |= 0x8000000000000000ULL;   /* positive: set sign bit */
    buf[0] = (u >> 56) & 0xff;
    buf[1] = (u >> 48) & 0xff;
    buf[2] = (u >> 40) & 0xff;
    buf[3] = (u >> 32) & 0xff;
    buf[4] = (u >> 24) & 0xff;
    buf[5] = (u >> 16) & 0xff;
    buf[6] = (u >> 8) & 0xff;
    buf[7] = u & 0xff;
    if (mlen) memcpy(buf + 8, member, mlen);
    return 8 + (int)mlen;
}

static int longestPrefix(const unsigned char *a, int al, const unsigned char *b, int bl) {
    int m = al < bl ? al : bl;
    int i;
    for (i = 0; i < m; i++)
        if (a[i] != b[i]) break;
    return i;
}

static int hasPrefix(const unsigned char *s, int sl, const unsigned char *p, int pl) {
    if (sl < pl) return 0;
    return pl == 0 || memcmp(s, p, pl) == 0;
}

static unsigned char *dupBytes(const unsigned char *p, int len) {
    if (len == 0) return NULL;
    unsigned char *b = zmalloc(len);
    memcpy(b, p, len);
    return b;
}

/* --------------------------------------------------------------------------
 * Node and block allocation
 * -------------------------------------------------------------------------- */

/* Allocate a fresh node (no children, no leaf). Returns the node index. */
static uint32_t allocateNode(zradix *t) {
    if (t->nodeCount == t->nodeCapacity) {
        t->nodeCapacity = t->nodeCapacity ? t->nodeCapacity * 2 : INITIAL_NODE_CAP;
        t->nodes = zrealloc(t->nodes, sizeof(zradixNode) * t->nodeCapacity);
    }
    uint32_t id = t->nodeCount++;
    zradixNode *n = &t->nodes[id];
    n->leaf = NULL;
    n->minLeaf = NULL;
    n->maxLeaf = NULL;
    n->leavesInSubtree = 0;
    n->prefix = NULL;
    n->prefixlen = 0;
    n->blockID = ZRADIX_INVALID_BLOCK;
    n->numedges = 0;
    return id;
}

/* Allocate a fresh 256-entry child block (all entries INVALID_NODE).
 * Returns the block index. */
static uint32_t allocateBlock(zradix *t) {
    if (t->blockCount == t->blockCapacity) {
        t->blockCapacity = t->blockCapacity ? t->blockCapacity * 2 : INITIAL_BLOCK_CAP;
        t->childPool = zrealloc(t->childPool, sizeof(uint32_t) * (size_t)t->blockCapacity * 256);
    }
    uint32_t id = t->blockCount++;
    uint32_t *base = t->childPool + ((size_t)id << 8);
    for (int i = 0; i < 256; i++)
        base[i] = ZRADIX_INVALID_NODE;
    return id;
}

static inline unsigned char *getNodePrefix(zradixNode *n) {
    return n->prefixlen <= 16 ? n->prefix.buf : n->prefix.ptr;
}

static inline void setNodePrefix(zradixNode *n, const unsigned char *p, int len) {
    if (n->prefixlen > 16) zfree(n->prefix.ptr);
    n->prefixlen = len;
    if (len <= 16) {
        if (len > 0 && p) memcpy(n->prefix.buf, p, len);
    } else {
        n->prefix.ptr = dupBytes(p, len);
    }
}

static inline void freeNodePrefix(zradixNode *n) {
    if (n->prefixlen > 16) zfree(n->prefix.ptr);
}

static inline zradixNode **getNodeEdges(zradixNode *n) {
    if (n->numedges <= 2) return n->edges.inline_edges;
    return n->edges.ext_edges;
}


/* --------------------------------------------------------------------------
 * Edge management: O(1) child lookup via the flat child pool.
 *
 * Each internal node has a blockID. The child at label 'c' is:
 *   childPool[(blockID << 8) + c]
 *
 * 'numedges' tracks the number of non-INVALID children for the "has children?"
 * test and the ordered iteration needed by computeLinks / searchLeafAt.
 * -------------------------------------------------------------------------- */

<<<<<<< HEAD
/* First index whose child label (prefix[0]) is >= 'label'. */
static int edgeLowerBound(zradixNode *n, unsigned char label) {
    int hi = n->numedges;
    if (hi <= 4) {
        for (int i = 0; i < hi; i++) {
            if (getNodePrefix(getNodeEdges(n)[i])[0] >= label) return i;
        }
        return hi;
    }
    int lo = 0;
    while (lo < hi) {
        int mid = (lo + hi) >> 1;
        if (getNodePrefix(getNodeEdges(n)[mid])[0] < label) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static zradixNode *getEdge(zradixNode *n, unsigned char label, int *idxout) {
    int i = edgeLowerBound(n, label);
    if (idxout) *idxout = i;
    if (i < n->numedges && getNodePrefix(getNodeEdges(n)[i])[0] == label)
        return getNodeEdges(n)[i];
    return NULL;
}

static void addEdge(zradixNode *n, unsigned char label, zradixNode *child) {
    int i = edgeLowerBound(n, label);
    zradixNode **edges = getNodeEdges(n);
    if (n->numedges + 1 <= 2) {
        /* Already inline, stays inline */
        memmove(&edges[i + 1], &edges[i], sizeof(zradixNode *) * (n->numedges - i));
    } else if (n->numedges + 1 == 3) {
        /* Transition from inline to external */
        zradixNode **ext = zmalloc(3 * sizeof(zradixNode *));
        for (int j = 0; j < i; j++) ext[j] = edges[j];
        for (int j = i; j < 2; j++) ext[j + 1] = edges[j];
        n->edges.ext_edges = ext;
        edges = ext;
    } else {
        /* Already external, grows */
        n->edges.ext_edges = zrealloc(n->edges.ext_edges, sizeof(zradixNode *) * (n->numedges + 1));
        edges = n->edges.ext_edges;
        memmove(&edges[i + 1], &edges[i], sizeof(zradixNode *) * (n->numedges - i));
    }
    edges[i] = child;
    n->numedges++;
}

static void replaceEdge(zradixNode *n, unsigned char label, zradixNode *child) {
    int idx;
    if (getEdge(n, label, &idx) != NULL)
        getNodeEdges(n)[idx] = child;
}

static void delEdge(zradixNode *n, unsigned char label) {
    int idx;
    if (getEdge(n, label, &idx) == NULL) return;
    zradixNode **edges = getNodeEdges(n);
    memmove(&edges[idx], &edges[idx + 1], sizeof(zradixNode *) * (n->numedges - idx - 1));
    n->numedges--;
    
    if (n->numedges == 2) {
        /* Transition from external to inline */
        zradixNode *e0 = edges[0], *e1 = edges[1];
        zfree(n->edges.ext_edges);
        n->edges.inline_edges[0] = e0;
        n->edges.inline_edges[1] = e1;
    } else if (n->numedges > 2) {
        /* Shrink external array */
        n->edges.ext_edges = zrealloc(n->edges.ext_edges, sizeof(zradixNode *) * n->numedges);
    }
=======
/* Look up child by label.  Returns ZRADIX_INVALID_NODE if absent. */
static uint32_t findChild(zradix *t, uint32_t nodeID, unsigned char label) {
    zradixNode *n = &t->nodes[nodeID];
    if (n->blockID == ZRADIX_INVALID_BLOCK)
        return ZRADIX_INVALID_NODE;
    return t->childPool[((size_t)n->blockID << 8) + label];
}

/* Set (or overwrite) the child at label. Allocates a block lazily. */
static void setChild(zradix *t, uint32_t nodeID, unsigned char label, uint32_t childID) {
    zradixNode *n = &t->nodes[nodeID];
    if (n->blockID == ZRADIX_INVALID_BLOCK)
        n->blockID = allocateBlock(t);
    uint32_t *slot = &t->childPool[((size_t)n->blockID << 8) + label];
    if (*slot == ZRADIX_INVALID_NODE && childID != ZRADIX_INVALID_NODE)
        n->numedges++;
    else if (*slot != ZRADIX_INVALID_NODE && childID == ZRADIX_INVALID_NODE)
        n->numedges--;
    *slot = childID;
}

/* Remove the child at label (set to INVALID). */
static void delChild(zradix *t, uint32_t nodeID, unsigned char label) {
    setChild(t, nodeID, label, ZRADIX_INVALID_NODE);
}

/* Return the label (0..255) of the first (lowest) child, or -1 if none. */
static int firstChildLabel(zradix *t, uint32_t nodeID) {
    zradixNode *n = &t->nodes[nodeID];
    if (n->blockID == ZRADIX_INVALID_BLOCK || n->numedges == 0)
        return -1;
    uint32_t *base = t->childPool + ((size_t)n->blockID << 8);
    for (int i = 0; i < 256; i++)
        if (base[i] != ZRADIX_INVALID_NODE) return i;
    return -1;
}

/* Return the label of the last (highest) child, or -1 if none. */
static int lastChildLabel(zradix *t, uint32_t nodeID) {
    zradixNode *n = &t->nodes[nodeID];
    if (n->blockID == ZRADIX_INVALID_BLOCK || n->numedges == 0)
        return -1;
    uint32_t *base = t->childPool + ((size_t)n->blockID << 8);
    for (int i = 255; i >= 0; i--)
        if (base[i] != ZRADIX_INVALID_NODE) return i;
    return -1;
}

/* Return the label of the child just before 'label' in the block, or -1. */
static int prevChildLabel(zradix *t, uint32_t nodeID, unsigned char label) {
    zradixNode *n = &t->nodes[nodeID];
    if (n->blockID == ZRADIX_INVALID_BLOCK) return -1;
    uint32_t *base = t->childPool + ((size_t)n->blockID << 8);
    for (int i = (int)label - 1; i >= 0; i--)
        if (base[i] != ZRADIX_INVALID_NODE) return i;
    return -1;
}

/* Return the label of the child just after 'label' in the block, or -1. */
static int nextChildLabel(zradix *t, uint32_t nodeID, unsigned char label) {
    zradixNode *n = &t->nodes[nodeID];
    if (n->blockID == ZRADIX_INVALID_BLOCK) return -1;
    uint32_t *base = t->childPool + ((size_t)n->blockID << 8);
    for (int i = (int)label + 1; i < 256; i++)
        if (base[i] != ZRADIX_INVALID_NODE) return i;
    return -1;
}

/* If the node has exactly one child, return its label. Otherwise -1. */
static int soleChildLabel(zradix *t, uint32_t nodeID) {
    zradixNode *n = &t->nodes[nodeID];
    if (n->numedges != 1) return -1;
    return firstChildLabel(t, nodeID);
>>>>>>> 9fa653708 (fixes)
}

/* --------------------------------------------------------------------------
 * min/max, subtree counts and the sorted leaf linked list
 * -------------------------------------------------------------------------- */

static void updateMinMaxLeaves(zradix *t, uint32_t nodeID) {
    zradixNode *n = &t->nodes[nodeID];
    n->minLeaf = NULL;
    n->maxLeaf = NULL;

    if (n->leaf != NULL) {
        n->minLeaf = n->leaf;
<<<<<<< HEAD
    else if (n->numedges > 0)
        n->minLeaf = getNodeEdges(n)[0]->minLeaf;
    if (n->numedges > 0)
        n->maxLeaf = getNodeEdges(n)[n->numedges - 1]->maxLeaf;
=======
    } else if (n->numedges > 0) {
        int fl = firstChildLabel(t, nodeID);
        if (fl >= 0)
            n->minLeaf = t->nodes[findChild(t, nodeID, (unsigned char)fl)].minLeaf;
    }

    if (n->numedges > 0) {
        int ll = lastChildLabel(t, nodeID);
        if (ll >= 0)
            n->maxLeaf = t->nodes[findChild(t, nodeID, (unsigned char)ll)].maxLeaf;
    }
>>>>>>> 9fa653708 (fixes)
    if (n->maxLeaf == NULL && n->leaf != NULL)
        n->maxLeaf = n->leaf;
}

/* Splice 'leaf' into the sorted doubly linked list between 'pred' and 'succ'
 * (its in-order predecessor and successor). O(1). */
static void spliceLeaf(zradixLeaf *leaf, zradixLeaf *pred, zradixLeaf *succ) {
    leaf->prev = pred;
    leaf->next = succ;
    if (pred != NULL) pred->next = leaf;
    if (succ != NULL) succ->prev = leaf;
}

/* Full recompute of min/max, subtree leaf count and the boundary links across
 * all of a node's edges. Used only on the delete path, where the structure
 * (merges, edge removal) makes a targeted update fiddly; insert uses the
 * incremental updateMinMaxLeaves + spliceLeaf fast path instead. */
static void computeLinks(zradix *t, uint32_t nodeID) {
    zradixNode *n = &t->nodes[nodeID];
    updateMinMaxLeaves(t, nodeID);
    n->leavesInSubtree = 0;
    if (n->leaf != NULL)
        n->leavesInSubtree++;
<<<<<<< HEAD
    if (n->numedges > 0 && n->minLeaf != getNodeEdges(n)[0]->minLeaf) {
        if (n->minLeaf != NULL)
            n->minLeaf->next = getNodeEdges(n)[0]->minLeaf;
        if (getNodeEdges(n)[0]->minLeaf != NULL)
            getNodeEdges(n)[0]->minLeaf->prev = n->minLeaf;
    }
    for (int i = 0; i < n->numedges; i++) {
        n->leavesInSubtree += getNodeEdges(n)[i]->leavesInSubtree;
        zradixLeaf *maxFirst = getNodeEdges(n)[i]->maxLeaf;
        zradixLeaf *minSecond = (i + 1 < n->numedges)
                                    ? getNodeEdges(n)[i + 1]->minLeaf
                                    : NULL;
        if (maxFirst != NULL) maxFirst->next = minSecond;
        if (minSecond != NULL) minSecond->prev = maxFirst;
=======

    if (n->numedges == 0) return;

    int fl = firstChildLabel(t, nodeID);
    if (fl >= 0) {
        uint32_t firstChild = findChild(t, nodeID, (unsigned char)fl);
        if (n->minLeaf != t->nodes[firstChild].minLeaf) {
            if (n->minLeaf != NULL)
                n->minLeaf->next = t->nodes[firstChild].minLeaf;
            if (t->nodes[firstChild].minLeaf != NULL)
                t->nodes[firstChild].minLeaf->prev = n->minLeaf;
        }
    }

    /* Walk children in label order, summing counts and linking boundaries. */
    uint32_t *base = t->childPool + ((size_t)n->blockID << 8);
    int prevLabel = -1;
    for (int i = 0; i < 256; i++) {
        if (base[i] == ZRADIX_INVALID_NODE) continue;
        uint32_t cid = base[i];
        n->leavesInSubtree += t->nodes[cid].leavesInSubtree;

        if (prevLabel >= 0) {
            uint32_t prevChild = base[prevLabel];
            zradixLeaf *maxFirst = t->nodes[prevChild].maxLeaf;
            zradixLeaf *minSecond = t->nodes[cid].minLeaf;
            if (maxFirst != NULL) maxFirst->next = minSecond;
            if (minSecond != NULL) minSecond->prev = maxFirst;
        }
        prevLabel = i;
>>>>>>> 9fa653708 (fixes)
    }

    /* Link the last child's maxLeaf to NULL (end of this subtree's list). */
    if (prevLabel >= 0) {
        uint32_t lastChild = base[prevLabel];
        zradixLeaf *maxLast = t->nodes[lastChild].maxLeaf;
        if (maxLast != NULL) maxLast->next = NULL;
    }

    /* Re-read n since the pointer may have been invalidated (though we didn't
     * grow the vector in this function, it's good practice). */
    n = &t->nodes[nodeID];
    /* Fix the last child's maxLeaf->next: it should point to whatever comes
     * after this entire subtree.  The caller (mergeChild / rDetach) handles
     * the outer boundary stitching through its own computeLinks chain. */
}

/* --------------------------------------------------------------------------
 * Construction / teardown
 * -------------------------------------------------------------------------- */

zradix *zradixNew(void) {
    zradix *t = zmalloc(sizeof(*t));
    t->nodes = NULL;
    t->nodeCount = 0;
    t->nodeCapacity = 0;
    t->childPool = NULL;
    t->blockCount = 0;
    t->blockCapacity = 0;
    t->size = 0;
    /* Allocate the root node (index 0). */
    allocateNode(t);
    return t;
}

zradixLeaf *zradixNewLeaf(const char *member, size_t mlen, double score) {
    /* Embed the member sds in the same allocation as the leaf (one malloc). */
    char type = sdsReqType(mlen);
    size_t bufsz = sdsHdrSize(type) + mlen + 1;
    zradixLeaf *l = zmalloc(sizeof(*l) + bufsz);
    l->score = score;
    l->next = NULL;
    l->prev = NULL;
    l->member = sdsnewplacement((char *)l + sizeof(*l), bufsz, type, member, mlen);
    return l;
}

static void freeNodeContents(zradix *t, uint32_t nodeID) {
    zradixNode *n = &t->nodes[nodeID];
    if (n->leaf != NULL)
        zfree(n->leaf);            /* embedded member is freed with the leaf */
<<<<<<< HEAD
    for (int i = 0; i < n->numedges; i++)
        freeNodeRec(getNodeEdges(n)[i]);
    if (n->numedges > 2) zfree(n->edges.ext_edges);
    freeNodePrefix(n);
    zfree(n);
=======

    /* Recurse into children. */
    if (n->blockID != ZRADIX_INVALID_BLOCK) {
        uint32_t *base = t->childPool + ((size_t)n->blockID << 8);
        for (int i = 0; i < 256; i++) {
            if (base[i] != ZRADIX_INVALID_NODE)
                freeNodeContents(t, base[i]);
        }
    }
    zfree(n->prefix);
>>>>>>> 9fa653708 (fixes)
}

void zradixFree(zradix *t) {
    if (t == NULL) return;
    /* Free all node-owned heap data (leaves, prefixes). */
    if (t->nodeCount > 0)
        freeNodeContents(t, ROOT);
    /* Free the node and child pool vectors themselves. */
    zfree(t->nodes);
    zfree(t->childPool);
    zfree(t);
}

<<<<<<< HEAD
/* Free only the node shell (prefix + edge array + the node struct). The leaf
 * and the child nodes/edges it pointed to must already have been handled. */
static void freeNodeShell(zradixNode *n) {
    if (n->numedges > 2) zfree(n->edges.ext_edges);
    freeNodePrefix(n);
    zfree(n);
}

=======
>>>>>>> 9fa653708 (fixes)
/* --------------------------------------------------------------------------
 * Insert
 * -------------------------------------------------------------------------- */

static void shrinkPrefixFront(zradix *t, uint32_t nodeID, int cut) {
    zradixNode *n = &t->nodes[nodeID];
    int nl = n->prefixlen - cut;
    unsigned char *np = dupBytes(getNodePrefix(n) + cut, nl);
    setNodePrefix(n, np, nl);
    zfree(np);
}

<<<<<<< HEAD
/* In-order leaf immediately before the subtree rooted at edges[idx] of n,
 * given 'pred' = the leaf before n's whole subtree. n's own leaf (if any) sorts
 * before all of n's children. */
static zradixLeaf *leftBoundary(zradixNode *n, int idx, zradixLeaf *pred) {
    if (idx > 0) return getNodeEdges(n)[idx - 1]->maxLeaf;
=======
/* In-order leaf immediately before the child at 'label' of nodeID,
 * given 'pred' = the leaf before this node's whole subtree. */
static zradixLeaf *leftBoundary(zradix *t, uint32_t nodeID, unsigned char label,
                                 zradixLeaf *pred) {
    int pl = prevChildLabel(t, nodeID, label);
    if (pl >= 0)
        return t->nodes[findChild(t, nodeID, (unsigned char)pl)].maxLeaf;
    zradixNode *n = &t->nodes[nodeID];
>>>>>>> 9fa653708 (fixes)
    if (n->leaf != NULL) return n->leaf;
    return pred;
}

<<<<<<< HEAD
/* In-order leaf immediately after the subtree rooted at edges[idx] of n, given
 * 'succ' = the leaf after n's whole subtree. */
static zradixLeaf *rightBoundary(zradixNode *n, int idx, zradixLeaf *succ) {
    if (idx + 1 < n->numedges) return getNodeEdges(n)[idx + 1]->minLeaf;
=======
/* In-order leaf immediately after the child at 'label' of nodeID,
 * given 'succ' = the leaf after this node's whole subtree. */
static zradixLeaf *rightBoundary(zradix *t, uint32_t nodeID, unsigned char label,
                                  zradixLeaf *succ) {
    int nl = nextChildLabel(t, nodeID, label);
    if (nl >= 0)
        return t->nodes[findChild(t, nodeID, (unsigned char)nl)].minLeaf;
>>>>>>> 9fa653708 (fixes)
    return succ;
}

/* Recursive insert. 'search' is the remaining unconsumed suffix of the key.
 * 'pred'/'succ' are the in-order leaves bounding this subtree, threaded down so
 * the new leaf can be spliced into the sorted list in O(1) and counts updated
 * incrementally. */
static void rInsert(zradix *t, uint32_t nodeID, const unsigned char *search, int slen,
                    zradixLeaf *leaf, zradixLeaf *pred, zradixLeaf *succ,
                    int *added) {
    /* Key exhaustion: the leaf lives exactly at this node. */
    if (slen == 0) {
        zradixNode *n = &t->nodes[nodeID];
        if (n->leaf != NULL) {
            /* Should not happen (dict guards uniqueness); replace defensively. */
            spliceLeaf(leaf, n->leaf->prev, n->leaf->next);
            sdsfree(n->leaf->member);
            zfree(n->leaf);
            n->leaf = leaf;
            *added = 0;
            updateMinMaxLeaves(t, nodeID);
            return;
        }
<<<<<<< HEAD
        zradixLeaf *s = (n->numedges > 0) ? getNodeEdges(n)[0]->minLeaf : succ;
=======
        int fl = firstChildLabel(t, nodeID);
        zradixLeaf *s = (fl >= 0) ? t->nodes[findChild(t, nodeID, (unsigned char)fl)].minLeaf : succ;
>>>>>>> 9fa653708 (fixes)
        spliceLeaf(leaf, pred, s);
        n = &t->nodes[nodeID]; /* re-fetch after potential realloc in findChild (no realloc, but safe) */
        n->leaf = leaf;
        n->leavesInSubtree++;
        *added = 1;
        updateMinMaxLeaves(t, nodeID);
        return;
    }

    unsigned char label = search[0];
    uint32_t childID = findChild(t, nodeID, label);

<<<<<<< HEAD
    /* No matching edge: attach a fresh leaf node at its sorted position. */
    if (child == NULL) {
        idx = edgeLowerBound(n, search[0]);
        zradixLeaf *p = leftBoundary(n, idx, pred);
        zradixLeaf *s = (idx < n->numedges) ? getNodeEdges(n)[idx]->minLeaf : succ;
        spliceLeaf(leaf, p, s);

        zradixNode *nn = newNode();
        nn->leaf = leaf;
        nn->minLeaf = leaf;
        nn->maxLeaf = leaf;
        nn->leavesInSubtree = 1;
        setNodePrefix(nn, search, slen);
        addEdge(n, search[0], nn);
        n->leavesInSubtree++;
=======
    /* No matching edge: attach a fresh leaf node. */
    if (childID == ZRADIX_INVALID_NODE) {
        zradixLeaf *p = leftBoundary(t, nodeID, label, pred);
        int nl = nextChildLabel(t, nodeID, label);
        zradixLeaf *s = (nl >= 0) ? t->nodes[findChild(t, nodeID, (unsigned char)nl)].minLeaf : succ;
        spliceLeaf(leaf, p, s);

        uint32_t nn = allocateNode(t);
        /* After allocateNode, re-read all node pointers! The vector may have
         * grown and been reallocated. */
        t->nodes[nn].leaf = leaf;
        t->nodes[nn].minLeaf = leaf;
        t->nodes[nn].maxLeaf = leaf;
        t->nodes[nn].leavesInSubtree = 1;
        t->nodes[nn].prefix = dupBytes(search, slen);
        t->nodes[nn].prefixlen = slen;
        setChild(t, nodeID, label, nn);
        t->nodes[nodeID].leavesInSubtree++;
>>>>>>> 9fa653708 (fixes)
        *added = 1;
        updateMinMaxLeaves(t, nodeID);
        return;
    }

<<<<<<< HEAD
    int cp = longestPrefix(search, slen, getNodePrefix(child), child->prefixlen);
=======
    zradixNode *child = &t->nodes[childID];
    int cp = longestPrefix(search, slen, child->prefix, child->prefixlen);
>>>>>>> 9fa653708 (fixes)
    if (cp == child->prefixlen) {
        /* Whole child prefix matched: descend with refined bounds. */
        zradixLeaf *p = leftBoundary(t, nodeID, label, pred);
        zradixLeaf *s = rightBoundary(t, nodeID, label, succ);
        rInsert(t, childID, search + cp, slen - cp, leaf, p, s, added);
        if (*added) t->nodes[nodeID].leavesInSubtree++;
        updateMinMaxLeaves(t, nodeID);
        return;
    }

<<<<<<< HEAD
    /* Split the child node at the common prefix. The bounds around the split
     * node's subtree are the same as those around the old child. */
    zradixLeaf *pSplit = leftBoundary(n, idx, pred);
    zradixLeaf *sSplit = rightBoundary(n, idx, succ);
    unsigned char childLabel = getNodePrefix(child)[cp];

    zradixNode *splitNode = newNode();
    setNodePrefix(splitNode, search, cp);
    replaceEdge(n, search[0], splitNode);
=======
    /* Split the child node at the common prefix. */
    zradixLeaf *pSplit = leftBoundary(t, nodeID, label, pred);
    zradixLeaf *sSplit = rightBoundary(t, nodeID, label, succ);

    /* Need to read childLabel BEFORE allocating the split node (which may
     * realloc the nodes vector and invalidate child pointer). */
    unsigned char childLabel = t->nodes[childID].prefix[cp];
>>>>>>> 9fa653708 (fixes)

    uint32_t splitID = allocateNode(t);
    /* After allocateNode, all node pointers are potentially invalidated! */
    t->nodes[splitID].prefix = dupBytes(search, cp);
    t->nodes[splitID].prefixlen = cp;

    /* Replace the edge from parent to old child with edge to split node. */
    setChild(t, nodeID, label, splitID);

    /* Re-attach the existing child under the split node. */
    setChild(t, splitID, childLabel, childID);
    shrinkPrefixFront(t, childID, cp);
    t->nodes[splitID].leavesInSubtree = t->nodes[childID].leavesInSubtree;

    const unsigned char *s2 = search + cp;
    int s2len = slen - cp;
    if (s2len == 0) {
        /* New key terminates at the split node. */
        spliceLeaf(leaf, pSplit, t->nodes[childID].minLeaf);
        t->nodes[splitID].leaf = leaf;
    } else {
<<<<<<< HEAD
        /* New sibling leaf node under the split node; its order vs child is
         * decided by the diverging label. */
        zradixNode *nn = newNode();
        nn->leaf = leaf;
        nn->minLeaf = leaf;
        nn->maxLeaf = leaf;
        nn->leavesInSubtree = 1;
        setNodePrefix(nn, s2, s2len);
        addEdge(splitNode, s2[0], nn);
=======
        /* New sibling leaf node under the split node. */
        uint32_t nn = allocateNode(t);
        /* After allocateNode, re-read! */
        t->nodes[nn].leaf = leaf;
        t->nodes[nn].minLeaf = leaf;
        t->nodes[nn].maxLeaf = leaf;
        t->nodes[nn].leavesInSubtree = 1;
        t->nodes[nn].prefix = dupBytes(s2, s2len);
        t->nodes[nn].prefixlen = s2len;
        setChild(t, splitID, s2[0], nn);
>>>>>>> 9fa653708 (fixes)
        if (s2[0] < childLabel)
            spliceLeaf(leaf, pSplit, t->nodes[childID].minLeaf);
        else
            spliceLeaf(leaf, t->nodes[childID].maxLeaf, sSplit);
    }
    t->nodes[splitID].leavesInSubtree++;
    updateMinMaxLeaves(t, splitID);
    t->nodes[nodeID].leavesInSubtree++;
    *added = 1;
    updateMinMaxLeaves(t, nodeID);
}

int zradixInsert(zradix *t, const unsigned char *k, int klen, zradixLeaf *leaf) {
    int added = 0;
    rInsert(t, ROOT, k, klen, leaf, NULL, NULL, &added);
    if (added) t->size++;
    return added;
}

/* --------------------------------------------------------------------------
 * Delete / detach
 * -------------------------------------------------------------------------- */

<<<<<<< HEAD
/* Collapse a node that has no leaf and exactly one edge into that child. */
static void mergeChild(zradixNode *n) {
    zradixNode *child = getNodeEdges(n)[0];
=======
/* Collapse a node that has no leaf and exactly one edge into that child.
 * The child's node-owned data (prefix, leaf, children) is absorbed. */
static void mergeChild(zradix *t, uint32_t nodeID) {
    int cl = soleChildLabel(t, nodeID);
    if (cl < 0) return;     /* safety: should not happen */
    uint32_t childID = findChild(t, nodeID, (unsigned char)cl);
    zradixNode *n = &t->nodes[nodeID];
    zradixNode *child = &t->nodes[childID];

>>>>>>> 9fa653708 (fixes)
    int nl = n->prefixlen + child->prefixlen;
    unsigned char *np = nl > 0 ? zmalloc(nl) : NULL;
    if (n->prefixlen) memcpy(np, getNodePrefix(n), n->prefixlen);
    if (child->prefixlen) memcpy(np + n->prefixlen, getNodePrefix(child), child->prefixlen);
    setNodePrefix(n, np, nl);
    if (np) zfree(np);
    
    n->leaf = child->leaf;
<<<<<<< HEAD
    if (n->numedges > 2) zfree(n->edges.ext_edges);
    n->edges = child->edges;
    n->numedges = child->numedges;
    
    child->numedges = 0;
    /* don't free child's ext_edges because n took ownership of it */
    freeNodeShell(child);
=======

    /* Remove the edge from nodeID to child, then adopt child's block. */
    delChild(t, nodeID, (unsigned char)cl);
    n->blockID = child->blockID;
    n->numedges = child->numedges;

    /* The child node is now dead — free its prefix only (leaf is adopted). */
    zfree(child->prefix);
    child->prefix = NULL;
    child->blockID = ZRADIX_INVALID_BLOCK;
    child->numedges = 0;
    child->leaf = NULL;
>>>>>>> 9fa653708 (fixes)

    computeLinks(t, nodeID);
}

/* Recursive detach. Returns the removed leaf (not freed), or NULL. */
static zradixLeaf *rDetach(zradix *t, uint32_t nodeID,
                           const unsigned char *search, int slen) {
    if (slen == 0) {
        zradixNode *n = &t->nodes[nodeID];
        if (n->leaf == NULL) return NULL;
        zradixLeaf *old = n->leaf;
        /* Unlink from doubly linked list. */
        if (old->prev) old->prev->next = old->next;
        if (old->next) old->next->prev = old->prev;
        old->prev = NULL;
        old->next = NULL;
        n->leaf = NULL;
        n->minLeaf = NULL;
        n->maxLeaf = NULL;
        if (nodeID != ROOT && t->nodes[nodeID].numedges == 1)
            mergeChild(t, nodeID);
        computeLinks(t, nodeID);
        return old;
    }

    unsigned char label = search[0];
<<<<<<< HEAD
    int idx;
    zradixNode *child = getEdge(n, label, &idx);
    if (child == NULL || !hasPrefix(search, slen, getNodePrefix(child), child->prefixlen))
=======
    uint32_t childID = findChild(t, nodeID, label);
    if (childID == ZRADIX_INVALID_NODE) return NULL;
    zradixNode *child = &t->nodes[childID];
    if (!hasPrefix(search, slen, child->prefix, child->prefixlen))
>>>>>>> 9fa653708 (fixes)
        return NULL;

    zradixLeaf *leaf = rDetach(t, childID, search + child->prefixlen,
                               slen - child->prefixlen);
    if (leaf == NULL) return NULL;

    /* Re-fetch child pointer (mergeChild may have reallocated). */
    child = &t->nodes[childID];
    if (child->leaf == NULL && child->numedges == 0) {
        zfree(child->prefix);
        child->prefix = NULL;
        delChild(t, nodeID, label);
        if (nodeID != ROOT && t->nodes[nodeID].numedges == 1 && t->nodes[nodeID].leaf == NULL)
            mergeChild(t, nodeID);
    }
    computeLinks(t, nodeID);
    return leaf;
}

zradixLeaf *zradixDetach(zradix *t, const unsigned char *k, int klen) {
    zradixLeaf *leaf = rDetach(t, ROOT, k, klen);
    if (leaf != NULL) t->size--;
    return leaf;
}

/* --------------------------------------------------------------------------
 * Index / rank lookup
 * -------------------------------------------------------------------------- */

static zradixLeaf *searchLeafAt(zradix *t, uint32_t nodeID, long idx) {
    while (nodeID != ZRADIX_INVALID_NODE) {
        zradixNode *n = &t->nodes[nodeID];
        if (idx == 0 && n->leaf != NULL)
            return n->leaf;
        if (n->leaf != NULL)
            idx--;
        if (n->leavesInSubtree <= idx)
            return NULL;
        if (n->numedges == 0)
            return NULL;

<<<<<<< HEAD
        long cumulative = 0;
        int ei = -1;
        zradixNode *next = NULL;
        for (int i = 0; i < n->numedges; i++) {
            cumulative += getNodeEdges(n)[i]->leavesInSubtree;
            if (cumulative > idx) {
                ei = i;
                next = getNodeEdges(n)[i];
=======
        /* Walk children in label order to find the one containing idx. */
        uint32_t *base = t->childPool + ((size_t)n->blockID << 8);
        uint32_t next = ZRADIX_INVALID_NODE;
        for (int i = 0; i < 256; i++) {
            if (base[i] == ZRADIX_INVALID_NODE) continue;
            long sub = t->nodes[base[i]].leavesInSubtree;
            if (idx < sub) {
                next = base[i];
>>>>>>> 9fa653708 (fixes)
                break;
            }
            idx -= sub;
        }
<<<<<<< HEAD
        if (next == NULL) return NULL;
        for (int i = 0; i < ei; i++)
            idx -= getNodeEdges(n)[i]->leavesInSubtree;
        n = next;
=======
        nodeID = next;
>>>>>>> 9fa653708 (fixes)
    }
    return NULL;
}

zradixLeaf *zradixLeafAtIndex(zradix *t, unsigned long idx) {
    return searchLeafAt(t, ROOT, (long)idx);
}

zradixLeaf *zradixMinLeaf(zradix *t) {
    if (t == NULL || t->nodeCount == 0) return NULL;
    return t->nodes[ROOT].minLeaf;
}

zradixLeaf *zradixMaxLeaf(zradix *t) {
    if (t == NULL || t->nodeCount == 0) return NULL;
    return t->nodes[ROOT].maxLeaf;
}

/* --------------------------------------------------------------------------
 * Memory accounting
 * -------------------------------------------------------------------------- */

<<<<<<< HEAD
static size_t allocSizeRec(zradixNode *n) {
    if (n == NULL) return 0;
    size_t size = sizeof(zradixNode);
    if (n->prefixlen > 16) size += n->prefixlen;
    if (n->numedges) size += (size_t)n->numedges * sizeof(zradixNode *);
    if (n->leaf != NULL)
        size += sizeof(zradixLeaf) + sdsAllocSize(n->leaf->member);
    for (int i = 0; i < n->numedges; i++)
        size += allocSizeRec(getNodeEdges(n)[i]);
=======
static size_t allocSizeRec(zradix *t, uint32_t nodeID) {
    zradixNode *n = &t->nodes[nodeID];
    size_t size = 0;  /* the node struct itself is part of the vector, counted separately */
    if (n->prefixlen) size += n->prefixlen;
    if (n->leaf != NULL)
        size += sizeof(zradixLeaf) + sdsAllocSize(n->leaf->member);

    if (n->blockID != ZRADIX_INVALID_BLOCK) {
        uint32_t *base = t->childPool + ((size_t)n->blockID << 8);
        for (int i = 0; i < 256; i++) {
            if (base[i] != ZRADIX_INVALID_NODE)
                size += allocSizeRec(t, base[i]);
        }
    }
>>>>>>> 9fa653708 (fixes)
    return size;
}

size_t zradixAllocSize(zradix *t) {
    if (t == NULL) return 0;
    size_t size = sizeof(zradix);
    /* Node vector. */
    size += (size_t)t->nodeCapacity * sizeof(zradixNode);
    /* Child pool. */
    size += (size_t)t->blockCapacity * 256 * sizeof(uint32_t);
    /* Per-node heap data (prefixes, leaves). */
    if (t->nodeCount > 0)
        size += allocSizeRec(t, ROOT);
    return size;
}
