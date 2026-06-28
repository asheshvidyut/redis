/* zradix.c - A "modified" radix tree for sorted sets.
 *
 * See zradix.h for an overview. This is a faithful, mutable (in-place) C port
 * of the immutable Go radix tree from treds. The Go version copies nodes for
 * persistence; here we mutate in place since the sorted set needs only a single
 * mutable instance. The structural algorithms (split on insert, merge on
 * delete) and the link/min/max/count bookkeeping in computeLinks() mirror the
 * original.
 */
#include <string.h>
#include <stdint.h>
#include <stdlib.h>

#include "zradix.h"
#include "zmalloc.h"

/* --------------------------------------------------------------------------
 * Small helpers
 * -------------------------------------------------------------------------- */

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

static zradixNode *newNode(void) {
    zradixNode *n = zcalloc(sizeof(*n));
    return n;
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
 * Edge management: a compact array of child pointers kept sorted by label,
 * where a child's label is children[i]->prefix[0] (labels are not stored
 * separately). Lookup is a binary search; this is the leanest layout
 * (8 bytes per child, no labels, no bitmap).
 * -------------------------------------------------------------------------- */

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
}

/* --------------------------------------------------------------------------
 * min/max, subtree counts and the sorted leaf linked list
 * -------------------------------------------------------------------------- */

static void updateMinMaxLeaves(zradixNode *n) {
    n->minLeaf = NULL;
    n->maxLeaf = NULL;
    if (n->leaf != NULL)
        n->minLeaf = n->leaf;
    else if (n->numedges > 0)
        n->minLeaf = getNodeEdges(n)[0]->minLeaf;
    if (n->numedges > 0)
        n->maxLeaf = getNodeEdges(n)[n->numedges - 1]->maxLeaf;
    if (n->maxLeaf == NULL && n->leaf != NULL)
        n->maxLeaf = n->leaf;
}

/* Splice 'leaf' into the sorted doubly linked list between 'pred' and 'succ'
 * (its in-order predecessor and successor). O(1). Used by the insert fast path
 * instead of re-walking every node's edge list. */
static void spliceLeaf(zradixLeaf *leaf, zradixLeaf *pred, zradixLeaf *succ) {
    leaf->prev = pred;
    leaf->next = succ;
    if (pred != NULL) pred->next = leaf;
    if (succ != NULL) succ->prev = leaf;
}

/* Full O(edges) recompute of min/max, subtree leaf count and the boundary
 * links across all of a node's edges. Used only on the delete path, where the
 * structure (merges, edge removal) makes a targeted update fiddly; insert uses
 * the incremental updateMinMaxLeaves + spliceLeaf fast path instead. */
static void computeLinks(zradixNode *n) {
    updateMinMaxLeaves(n);
    n->leavesInSubtree = 0;
    if (n->leaf != NULL)
        n->leavesInSubtree++;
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
    }
}

/* --------------------------------------------------------------------------
 * Construction / teardown
 * -------------------------------------------------------------------------- */

zradix *zradixNew(void) {
    zradix *t = zmalloc(sizeof(*t));
    t->root = newNode();
    t->size = 0;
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

static void freeNodeRec(zradixNode *n) {
    if (n == NULL) return;
    if (n->leaf != NULL)
        zfree(n->leaf);            /* embedded member is freed with the leaf */
    for (int i = 0; i < n->numedges; i++)
        freeNodeRec(getNodeEdges(n)[i]);
    if (n->numedges > 2) zfree(n->edges.ext_edges);
    freeNodePrefix(n);
    zfree(n);
}

void zradixFree(zradix *t) {
    if (t == NULL) return;
    freeNodeRec(t->root);
    zfree(t);
}

/* Free only the node shell (prefix + edge array + the node struct). The leaf
 * and the child nodes/edges it pointed to must already have been handled. */
static void freeNodeShell(zradixNode *n) {
    if (n->numedges > 2) zfree(n->edges.ext_edges);
    freeNodePrefix(n);
    zfree(n);
}

/* --------------------------------------------------------------------------
 * Insert
 * -------------------------------------------------------------------------- */

static void shrinkPrefixFront(zradixNode *n, int cut) {
    int nl = n->prefixlen - cut;
    unsigned char *np = dupBytes(getNodePrefix(n) + cut, nl);
    setNodePrefix(n, np, nl);
    zfree(np);
}

/* In-order leaf immediately before the subtree rooted at edges[idx] of n,
 * given 'pred' = the leaf before n's whole subtree. n's own leaf (if any) sorts
 * before all of n's children. */
static zradixLeaf *leftBoundary(zradixNode *n, int idx, zradixLeaf *pred) {
    if (idx > 0) return getNodeEdges(n)[idx - 1]->maxLeaf;
    if (n->leaf != NULL) return n->leaf;
    return pred;
}

/* In-order leaf immediately after the subtree rooted at edges[idx] of n, given
 * 'succ' = the leaf after n's whole subtree. */
static zradixLeaf *rightBoundary(zradixNode *n, int idx, zradixLeaf *succ) {
    if (idx + 1 < n->numedges) return getNodeEdges(n)[idx + 1]->minLeaf;
    return succ;
}

/* Recursive insert. 'search' is the remaining unconsumed suffix of the key.
 * 'pred'/'succ' are the in-order leaves bounding n's subtree, threaded down so
 * the new leaf can be spliced into the sorted list in O(1) and counts updated
 * incrementally, avoiding any full edge-list rescan. */
static void rInsert(zradixNode *n, const unsigned char *search, int slen,
                    zradixLeaf *leaf, zradixLeaf *pred, zradixLeaf *succ,
                    int *added) {
    /* Key exhaustion: the leaf lives exactly at this node, sorting before any
     * of this node's children. */
    if (slen == 0) {
        if (n->leaf != NULL) {
            /* Should not happen (dict guards uniqueness); replace defensively. */
            spliceLeaf(leaf, n->leaf->prev, n->leaf->next);
            sdsfree(n->leaf->member);
            zfree(n->leaf);
            n->leaf = leaf;
            *added = 0;
            updateMinMaxLeaves(n);
            return;
        }
        zradixLeaf *s = (n->numedges > 0) ? getNodeEdges(n)[0]->minLeaf : succ;
        spliceLeaf(leaf, pred, s);
        n->leaf = leaf;
        n->leavesInSubtree++;
        *added = 1;
        updateMinMaxLeaves(n);
        return;
    }

    int idx;
    zradixNode *child = getEdge(n, search[0], &idx);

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
        *added = 1;
        updateMinMaxLeaves(n);
        return;
    }

    int cp = longestPrefix(search, slen, getNodePrefix(child), child->prefixlen);
    if (cp == child->prefixlen) {
        /* Whole child prefix matched: descend with refined bounds. */
        zradixLeaf *p = leftBoundary(n, idx, pred);
        zradixLeaf *s = rightBoundary(n, idx, succ);
        rInsert(child, search + cp, slen - cp, leaf, p, s, added);
        if (*added) n->leavesInSubtree++;
        updateMinMaxLeaves(n);
        return;
    }

    /* Split the child node at the common prefix. The bounds around the split
     * node's subtree are the same as those around the old child. */
    zradixLeaf *pSplit = leftBoundary(n, idx, pred);
    zradixLeaf *sSplit = rightBoundary(n, idx, succ);
    unsigned char childLabel = getNodePrefix(child)[cp];

    zradixNode *splitNode = newNode();
    setNodePrefix(splitNode, search, cp);
    replaceEdge(n, search[0], splitNode);

    /* Re-attach the existing child under the split node (its leaves and their
     * links are untouched). */
    addEdge(splitNode, childLabel, child);
    shrinkPrefixFront(child, cp);
    splitNode->leavesInSubtree = child->leavesInSubtree;

    const unsigned char *s2 = search + cp;
    int s2len = slen - cp;
    if (s2len == 0) {
        /* New key terminates at the split node, sorting before child. */
        spliceLeaf(leaf, pSplit, child->minLeaf);
        splitNode->leaf = leaf;
    } else {
        /* New sibling leaf node under the split node; its order vs child is
         * decided by the diverging label. */
        zradixNode *nn = newNode();
        nn->leaf = leaf;
        nn->minLeaf = leaf;
        nn->maxLeaf = leaf;
        nn->leavesInSubtree = 1;
        setNodePrefix(nn, s2, s2len);
        addEdge(splitNode, s2[0], nn);
        if (s2[0] < childLabel)
            spliceLeaf(leaf, pSplit, child->minLeaf);
        else
            spliceLeaf(leaf, child->maxLeaf, sSplit);
    }
    splitNode->leavesInSubtree++;
    updateMinMaxLeaves(splitNode);
    n->leavesInSubtree++;
    *added = 1;
    updateMinMaxLeaves(n);
}

int zradixInsert(zradix *t, const unsigned char *k, int klen, zradixLeaf *leaf) {
    int added = 0;
    rInsert(t->root, k, klen, leaf, NULL, NULL, &added);
    if (added) t->size++;
    return added;
}

/* --------------------------------------------------------------------------
 * Delete / detach
 * -------------------------------------------------------------------------- */

/* Collapse a node that has no leaf and exactly one edge into that child. */
static void mergeChild(zradixNode *n) {
    zradixNode *child = getNodeEdges(n)[0];
    int nl = n->prefixlen + child->prefixlen;
    unsigned char *np = nl > 0 ? zmalloc(nl) : NULL;
    if (n->prefixlen) memcpy(np, getNodePrefix(n), n->prefixlen);
    if (child->prefixlen) memcpy(np + n->prefixlen, getNodePrefix(child), child->prefixlen);
    setNodePrefix(n, np, nl);
    if (np) zfree(np);
    
    n->leaf = child->leaf;
    if (n->numedges > 2) zfree(n->edges.ext_edges);
    n->edges = child->edges;
    n->numedges = child->numedges;
    
    child->numedges = 0;
    /* don't free child's ext_edges because n took ownership of it */
    freeNodeShell(child);

    computeLinks(n);
}

/* Recursive detach. Returns the removed leaf (not freed), or NULL. */
static zradixLeaf *rDetach(zradix *t, zradixNode *n,
                           const unsigned char *search, int slen) {
    if (slen == 0) {
        if (n->leaf == NULL) return NULL;
        zradixLeaf *old = n->leaf;
        n->leaf = NULL;
        n->minLeaf = NULL;
        n->maxLeaf = NULL;
        if (n != t->root && n->numedges == 1)
            mergeChild(n);
        computeLinks(n);
        return old;
    }

    unsigned char label = search[0];
    int idx;
    zradixNode *child = getEdge(n, label, &idx);
    if (child == NULL || !hasPrefix(search, slen, getNodePrefix(child), child->prefixlen))
        return NULL;

    zradixLeaf *leaf = rDetach(t, child, search + child->prefixlen,
                               slen - child->prefixlen);
    if (leaf == NULL) return NULL;

    if (child->leaf == NULL && child->numedges == 0) {
        delEdge(n, label);
        freeNodeShell(child);
        if (n != t->root && n->numedges == 1 && n->leaf == NULL)
            mergeChild(n);
    }
    computeLinks(n);
    return leaf;
}

zradixLeaf *zradixDetach(zradix *t, const unsigned char *k, int klen) {
    zradixLeaf *leaf = rDetach(t, t->root, k, klen);
    if (leaf != NULL) t->size--;
    return leaf;
}

/* --------------------------------------------------------------------------
 * Index / rank lookup
 * -------------------------------------------------------------------------- */

static zradixLeaf *searchLeafAt(zradixNode *n, long idx) {
    while (n != NULL) {
        if (idx == 0 && n->leaf != NULL)
            return n->leaf;
        if (n->leaf != NULL)
            idx--;
        if (n->leavesInSubtree <= idx)
            return NULL;

        long cumulative = 0;
        int ei = -1;
        zradixNode *next = NULL;
        for (int i = 0; i < n->numedges; i++) {
            cumulative += getNodeEdges(n)[i]->leavesInSubtree;
            if (cumulative > idx) {
                ei = i;
                next = getNodeEdges(n)[i];
                break;
            }
        }
        if (next == NULL) return NULL;
        for (int i = 0; i < ei; i++)
            idx -= getNodeEdges(n)[i]->leavesInSubtree;
        n = next;
    }
    return NULL;
}

zradixLeaf *zradixLeafAtIndex(zradix *t, unsigned long idx) {
    return searchLeafAt(t->root, (long)idx);
}

/* --------------------------------------------------------------------------
 * Memory accounting
 * -------------------------------------------------------------------------- */

static size_t allocSizeRec(zradixNode *n) {
    if (n == NULL) return 0;
    size_t size = sizeof(zradixNode);
    if (n->prefixlen > 16) size += n->prefixlen;
    if (n->numedges) size += (size_t)n->numedges * sizeof(zradixNode *);
    if (n->leaf != NULL)
        size += sizeof(zradixLeaf) + sdsAllocSize(n->leaf->member);
    for (int i = 0; i < n->numedges; i++)
        size += allocSizeRec(getNodeEdges(n)[i]);
    return size;
}

size_t zradixAllocSize(zradix *t) {
    if (t == NULL) return 0;
    return sizeof(zradix) + allocSizeRec(t->root);
}
