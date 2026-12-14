// lru.c - small LRU cache of recent path -> storage server lookups
//
// Fixes over the first version (which lived in ser.c):
//  - move-to-front no longer drops every entry in front of the accessed one
//  - entries own a copy of the path instead of pointing at shared structs
//  - deleting a folder invalidates every cached path below it
//  - hit/miss counters so the cache's effect can be measured

#include <stdlib.h>
#include <string.h>

#ifndef MAX_PATH_LEN
#define MAX_PATH_LEN 512
#endif

struct LRU_Node
{
    char path[MAX_PATH_LEN];
    int storageNumber;
    struct LRU_Node *prev, *next;
};

struct LRU_Cache
{
    struct LRU_Node *head, *tail;
    int count, capacity;
    long hits, misses;
};

struct LRU_Cache *createLRUCache(int capacity)
{
    struct LRU_Cache *c = calloc(1, sizeof(struct LRU_Cache));
    if (c)
        c->capacity = capacity;
    return c;
}

static void lru_unlink(struct LRU_Cache *c, struct LRU_Node *n)
{
    if (n->prev)
        n->prev->next = n->next;
    else
        c->head = n->next;
    if (n->next)
        n->next->prev = n->prev;
    else
        c->tail = n->prev;
    n->prev = n->next = NULL;
}

static void lru_push_front(struct LRU_Cache *c, struct LRU_Node *n)
{
    n->prev = NULL;
    n->next = c->head;
    if (c->head)
        c->head->prev = n;
    c->head = n;
    if (!c->tail)
        c->tail = n;
}

// Returns the cached storage server index, or -1 on a miss.
int searchLRUCache(struct LRU_Cache *c, const char *path)
{
    if (c->capacity <= 0)
    {
        c->misses++;
        return -1;
    }
    for (struct LRU_Node *n = c->head; n; n = n->next)
    {
        if (strcmp(n->path, path) == 0)
        {
            if (n != c->head)
            {
                lru_unlink(c, n);
                lru_push_front(c, n);
            }
            c->hits++;
            return n->storageNumber;
        }
    }
    c->misses++;
    return -1;
}

void insertLRUCache(struct LRU_Cache *c, const char *path, int storageNumber)
{
    if (c->capacity <= 0)
        return;
    for (struct LRU_Node *n = c->head; n; n = n->next)
    {
        if (strcmp(n->path, path) == 0)
        {
            n->storageNumber = storageNumber;
            lru_unlink(c, n);
            lru_push_front(c, n);
            return;
        }
    }
    struct LRU_Node *n;
    if (c->count >= c->capacity)
    {
        n = c->tail; // reuse the least recently used node
        lru_unlink(c, n);
    }
    else
    {
        n = malloc(sizeof(struct LRU_Node));
        if (!n)
            return;
        c->count++;
    }
    strncpy(n->path, path, MAX_PATH_LEN - 1);
    n->path[MAX_PATH_LEN - 1] = '\0';
    n->storageNumber = storageNumber;
    lru_push_front(c, n);
}

// Remove path and every cached path below it.
void deleteLRUCache(struct LRU_Cache *c, const char *path)
{
    size_t len = strlen(path);
    struct LRU_Node *n = c->head;
    while (n)
    {
        struct LRU_Node *next = n->next;
        if (strncmp(n->path, path, len) == 0 && (n->path[len] == '\0' || n->path[len] == '/'))
        {
            lru_unlink(c, n);
            free(n);
            c->count--;
        }
        n = next;
    }
}
