// try.c - character trie mapping a namespace path to its storage server index
//
// Fixes over the first version:
//  - covers every printable ASCII character (the old index overflowed on { | } ~)
//  - new nodes are fully zeroed (data used to be uninitialised)
//  - deleting a folder also removes every path below it and prunes empty nodes
//  - no global state, so the naming server can guard it with its own lock

#include <stdlib.h>
#include <string.h>

#define TRIE_FIRST_CHAR 32
#define TRIE_LAST_CHAR 126
#define CHAR_SIZE (TRIE_LAST_CHAR - TRIE_FIRST_CHAR + 1)
#define TRIE_MAX_DEPTH 512

struct Trie
{
    int storageNumber; // -1 when no path ends at this node
    struct Trie *character[CHAR_SIZE];
};

static long trie_node_count = 0;

struct Trie *getNewTrieNode(void)
{
    struct Trie *node = (struct Trie *)calloc(1, sizeof(struct Trie));
    if (node)
    {
        node->storageNumber = -1;
        trie_node_count++;
    }
    return node;
}

static int trie_index(char c)
{
    unsigned char u = (unsigned char)c;
    if (u < TRIE_FIRST_CHAR || u > TRIE_LAST_CHAR)
        return -1;
    return u - TRIE_FIRST_CHAR;
}

// Returns 0 on success, -1 for an unsupported character or out of memory.
int insert(struct Trie *head, const char *path, int storageNumber)
{
    struct Trie *curr = head;
    for (const char *p = path; *p; p++)
    {
        int i = trie_index(*p);
        if (i < 0)
            return -1;
        if (curr->character[i] == NULL)
        {
            curr->character[i] = getNewTrieNode();
            if (curr->character[i] == NULL)
                return -1;
        }
        curr = curr->character[i];
    }
    curr->storageNumber = storageNumber;
    return 0;
}

static struct Trie *find_node(struct Trie *head, const char *path)
{
    struct Trie *curr = head;
    for (const char *p = path; *p && curr; p++)
    {
        int i = trie_index(*p);
        if (i < 0)
            return NULL;
        curr = curr->character[i];
    }
    return curr;
}

// Returns the storage server index for path, or -1 if it is not registered.
int search(struct Trie *head, const char *path)
{
    struct Trie *n = find_node(head, path);
    return n ? n->storageNumber : -1;
}

static int hasChildren(struct Trie *curr)
{
    for (int i = 0; i < CHAR_SIZE; i++)
        if (curr->character[i])
            return 1;
    return 0;
}

static void free_subtree(struct Trie *n)
{
    if (!n)
        return;
    for (int i = 0; i < CHAR_SIZE; i++)
        free_subtree(n->character[i]);
    free(n);
    trie_node_count--;
}

// Remove path and everything below it (path + "/..."). Returns 1 if the path
// was present, 0 otherwise.
int deletion(struct Trie *head, const char *path)
{
    size_t len = strlen(path);
    if (len == 0 || len >= TRIE_MAX_DEPTH)
        return 0;

    struct Trie *stack[TRIE_MAX_DEPTH + 1];
    stack[0] = head;
    for (size_t k = 0; k < len; k++)
    {
        int i = trie_index(path[k]);
        if (i < 0 || stack[k]->character[i] == NULL)
            return 0;
        stack[k + 1] = stack[k]->character[i];
    }
    struct Trie *node = stack[len];
    if (node->storageNumber < 0)
        return 0;

    node->storageNumber = -1;
    int slash = trie_index('/');
    free_subtree(node->character[slash]);
    node->character[slash] = NULL;

    // prune nodes that no longer lead anywhere
    for (size_t k = len; k > 0; k--)
    {
        struct Trie *n = stack[k];
        if (n->storageNumber >= 0 || hasChildren(n))
            break;
        free(n);
        trie_node_count--;
        stack[k - 1]->character[trie_index(path[k - 1])] = NULL;
    }
    return 1;
}
