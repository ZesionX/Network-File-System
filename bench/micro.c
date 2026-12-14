// micro.c - naming-server lookup microbenchmarks (single thread, no network)
//
//  1. trie lookup vs. a linear scan of the path list, for 1k / 10k / 100k paths
//  2. LRU cache hit rate on a skewed (Zipf 0.99) access pattern for several
//     cache sizes, and what the cache does to the cost of a lookup
//
// Output: CSV lines prefixed with "lookup," and "lru,"

#include "../working/common.h"
#include "../working/try.c"
#include "../working/lru.c"
#include <math.h>

static uint64_t rng = 0x2545F4914F6CDD1DULL;
static uint64_t next_rand(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static char **make_paths(int n)
{
    char **p = malloc((size_t)n * sizeof(char *));
    for (int i = 0; i < n; i++)
    {
        char buf[MAX_PATH_LEN];
        snprintf(buf, sizeof(buf), "./dir%02d/sub%03d/file%06d.txt", i % 16, (i / 16) % 100, i);
        p[i] = strdup(buf);
    }
    return p;
}

static volatile long sink;

int main(void)
{
    // ---- 1. trie vs linear scan
    int sizes[] = {1000, 10000, 100000};
    printf("lookup,paths,trie_ns,linear_ns,speedup,trie_nodes,trie_mb\n");
    for (int s = 0; s < 3; s++)
    {
        int n = sizes[s];
        char **p = make_paths(n);
        trie_node_count = 0;
        struct Trie *t = getNewTrieNode();
        for (int i = 0; i < n; i++)
            insert(t, p[i], i % 4);

        int q = 2000000;
        int *idx = malloc((size_t)q * sizeof(int));
        for (int i = 0; i < q; i++)
            idx[i] = (int)(next_rand() % (uint64_t)n);

        double t0 = now_sec();
        long acc = 0;
        for (int i = 0; i < q; i++)
            acc += search(t, p[idx[i]]);
        double trie_ns = (now_sec() - t0) * 1e9 / q;
        sink = acc;

        int ql = n >= 100000 ? 2000 : 20000; // linear scan is slow; fewer queries
        t0 = now_sec();
        acc = 0;
        for (int i = 0; i < ql; i++)
        {
            const char *want = p[idx[i]];
            for (int j = 0; j < n; j++)
                if (strcmp(p[j], want) == 0)
                {
                    acc += j % 4;
                    break;
                }
        }
        double lin_ns = (now_sec() - t0) * 1e9 / ql;
        sink = acc;
        printf("lookup,%d,%.0f,%.0f,%.0f,%ld,%.1f\n", n, trie_ns, lin_ns, lin_ns / trie_ns, trie_node_count,
               trie_node_count * (double)sizeof(struct Trie) / 1048576.0);
        free(idx);
    }

    // ---- 2. LRU cache on a Zipf(0.99) workload over 10k paths
    int n = 10000, q = 1000000;
    char **p = make_paths(n);
    struct Trie *t = getNewTrieNode();
    for (int i = 0; i < n; i++)
        insert(t, p[i], i % 4);
    double *cdf = malloc((size_t)n * sizeof(double));
    double sum = 0, acc = 0;
    for (int i = 0; i < n; i++)
        sum += 1.0 / pow(i + 1, 0.99);
    for (int i = 0; i < n; i++)
    {
        acc += 1.0 / pow(i + 1, 0.99) / sum;
        cdf[i] = acc;
    }
    int *idx = malloc((size_t)q * sizeof(int));
    for (int i = 0; i < q; i++)
    {
        double u = (double)(next_rand() >> 11) / 9007199254740992.0;
        int lo = 0, hi = n - 1;
        while (lo < hi)
        {
            int mid = (lo + hi) / 2;
            if (cdf[mid] < u)
                lo = mid + 1;
            else
                hi = mid;
        }
        idx[i] = lo;
    }

    printf("lru,capacity,hit_rate_pct,ns_per_lookup\n");
    int caps[] = {0, 5, 16, 64, 256};
    for (int c = 0; c < 5; c++)
    {
        struct LRU_Cache *cache = createLRUCache(caps[c]);
        double t0 = now_sec();
        long a = 0;
        for (int i = 0; i < q; i++)
        {
            const char *path = p[idx[i]];
            int ss = searchLRUCache(cache, path);
            if (ss < 0)
            {
                ss = search(t, path);
                insertLRUCache(cache, path, ss);
            }
            a += ss;
        }
        double ns = (now_sec() - t0) * 1e9 / q;
        sink = a;
        long h = cache->hits, m = cache->misses;
        printf("lru,%d,%.1f,%.0f\n", caps[c], h + m ? 100.0 * h / (h + m) : 0.0, ns);
    }
    return 0;
}
