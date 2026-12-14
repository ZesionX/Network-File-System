// ser.c - Naming Server
//
// Usage: ./s [-q] [-c lru-capacity] [-p ss-port] [-P client-port]
//
// Keeps the whole namespace in a trie (path -> storage server) with a small
// LRU cache in front of it. Clients ask it where a path lives; it forwards
// create/delete to the owning storage server and runs copies.
//
// Fixes over the first version:
//  - storage servers may register (or re-register) at any time, any number of
//    times; it no longer waits for exactly two before serving clients
//  - one lock guards the trie, the cache and the server table; one lock per
//    storage server serialises requests on its socket, so replies can no
//    longer reach the wrong client thread
//  - each client thread gets its own copy of its socket descriptor
//  - a monitor thread notices storage servers that disconnect, and clients
//    are told a server is offline instead of being sent to a dead port
//  - copy records the right destination path, and every path inside a
//    copied folder

#include "common.h"
#include "try.c"
#include "lru.c"
#include <limits.h>
#include <poll.h>
#include <spawn.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>

extern char **environ;

#define MAX_SS 32

struct StorageServer
{
    char ip[64];
    int cport;
    int sock;
    int alive;
    char root[PATH_MAX];
    pthread_mutex_t io_lock; // one request/reply at a time on sock
};

static struct StorageServer SS[MAX_SS];
static int num_ss = 0;
static pthread_mutex_t ns_lock = PTHREAD_MUTEX_INITIALIZER; // trie, cache, SS table
static struct Trie *trie;
static struct LRU_Cache *lruCache;
static int quiet = 0;
static long clients_connected = 0;

#define LOG(...)                 \
    do                           \
    {                            \
        if (!quiet)              \
        {                        \
            printf(__VA_ARGS__); \
            fflush(stdout);      \
        }                        \
    } while (0)

static int is_alive(int i) { return __atomic_load_n(&SS[i].alive, __ATOMIC_ACQUIRE); }
static void set_alive(int i, int v) { __atomic_store_n(&SS[i].alive, v, __ATOMIC_RELEASE); }

// Which storage server owns path? -1 if none.
static int lookup(const char *path)
{
    pthread_mutex_lock(&ns_lock);
    int ss = searchLRUCache(lruCache, path);
    if (ss < 0)
    {
        ss = search(trie, path);
        if (ss >= 0)
            insertLRUCache(lruCache, path, ss);
    }
    pthread_mutex_unlock(&ns_lock);
    return ss;
}

// Send one request to a storage server and wait for its reply.
static int ss_request(int i, const char *req, char *resp, size_t cap)
{
    struct StorageServer *s = &SS[i];
    pthread_mutex_lock(&s->io_lock);
    int rc = -1;
    if (is_alive(i) && s->sock >= 0 && send_msg(s->sock, req) == 0 && recv_msg(s->sock, resp, cap) >= 0)
        rc = 0;
    else
    {
        if (s->sock >= 0)
            close(s->sock);
        s->sock = -1;
        set_alive(i, 0);
        snprintf(resp, cap, "ERR Storage server is currently offline");
        LOG("Storage server %d is offline\n", i);
    }
    pthread_mutex_unlock(&s->io_lock);
    return rc;
}

// ---------------------------------------------------------------- storage servers

static void *handle_register(void *arg)
{
    int fd = *(int *)arg;
    free(arg);
    char buf[MAX_MSG + 1];
    int cport, n, off = 0;
    char ip[64];
    if (recv_msg(fd, buf, sizeof(buf)) < 0 ||
        sscanf(buf, "REGISTER %d %63s %d %n", &cport, ip, &n, &off) != 3 || off == 0)
    {
        close(fd);
        return NULL;
    }
    const char *root = buf + off;

    pthread_mutex_lock(&ns_lock);
    int idx = -1;
    for (int i = 0; i < num_ss; i++)
        if (SS[i].cport == cport && strcmp(SS[i].ip, ip) == 0)
            idx = i; // a server we already know is reconnecting
    int rejoin = idx >= 0;
    if (idx < 0 && num_ss < MAX_SS)
    {
        idx = num_ss++;
        SS[idx].sock = -1;
        snprintf(SS[idx].ip, sizeof(SS[idx].ip), "%s", ip);
        SS[idx].cport = cport;
    }
    if (idx >= 0)
        snprintf(SS[idx].root, sizeof(SS[idx].root), "%s", root);
    pthread_mutex_unlock(&ns_lock);
    if (idx < 0)
    {
        send_msg(fd, "ERR Too many storage servers");
        close(fd);
        return NULL;
    }

    for (int k = 0; k < n; k++)
    {
        if (recv_msg(fd, buf, sizeof(buf)) < 0)
        {
            close(fd);
            return NULL;
        }
        if (normalize_path(buf) < 0)
            continue;
        pthread_mutex_lock(&ns_lock);
        insert(trie, buf, idx);
        pthread_mutex_unlock(&ns_lock);
    }

    pthread_mutex_lock(&SS[idx].io_lock);
    if (SS[idx].sock >= 0)
        close(SS[idx].sock);
    SS[idx].sock = fd;
    send_fmt(fd, "OK %d", idx);
    set_alive(idx, 1);
    pthread_mutex_unlock(&SS[idx].io_lock);
    LOG("Storage server %d %s at %s:%d (%d paths, root %s)\n", idx, rejoin ? "reconnected" : "registered",
        ip, cport, n, SS[idx].root);
    return NULL;
}

static void *ss_accept_thread(void *arg)
{
    int lfd = *(int *)arg;
    for (;;)
    {
        int fd = tcp_accept(lfd);
        if (fd < 0)
            continue;
        int *p = malloc(sizeof(int));
        *p = fd;
        pthread_t t;
        if (pthread_create(&t, NULL, handle_register, p) == 0)
            pthread_detach(t);
        else
        {
            close(fd);
            free(p);
        }
    }
    return NULL;
}

// Notice storage servers that disconnect even when nobody is talking to them.
static void *monitor_thread(void *arg)
{
    (void)arg;
    for (;;)
    {
        usleep(500 * 1000);
        int n = __atomic_load_n(&num_ss, __ATOMIC_ACQUIRE);
        for (int i = 0; i < n; i++)
        {
            if (!is_alive(i) || pthread_mutex_trylock(&SS[i].io_lock) != 0)
                continue;
            if (SS[i].sock >= 0)
            {
                struct pollfd pfd = {SS[i].sock, POLLIN, 0};
                char c;
                // storage servers never send unprompted, so readable == closed
                if (poll(&pfd, 1, 0) > 0 && recv(SS[i].sock, &c, 1, MSG_PEEK | MSG_DONTWAIT) <= 0)
                {
                    close(SS[i].sock);
                    SS[i].sock = -1;
                    set_alive(i, 0);
                    LOG("Storage server %d disconnected\n", i);
                }
            }
            pthread_mutex_unlock(&SS[i].io_lock);
        }
    }
    return NULL;
}

// ---------------------------------------------------------------- copy

struct PathList
{
    char **v;
    int n, cap;
};

static void pl_add(struct PathList *l, const char *p)
{
    if (l->n == l->cap)
    {
        l->cap = l->cap ? l->cap * 2 : 32;
        l->v = realloc(l->v, (size_t)l->cap * sizeof(char *));
    }
    l->v[l->n++] = strdup(p);
}

static void collect_tree(const char *abs, const char *rel, struct PathList *l)
{
    DIR *d = opendir(abs);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
    {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char crel[MAX_PATH_LEN], cabs[PATH_MAX];
        if (snprintf(crel, sizeof(crel), "%s/%s", rel, e->d_name) >= (int)sizeof(crel) ||
            snprintf(cabs, sizeof(cabs), "%s/%s", abs, e->d_name) >= (int)sizeof(cabs))
            continue;
        pl_add(l, crel);
        struct stat st;
        if (lstat(cabs, &st) == 0 && S_ISDIR(st.st_mode))
            collect_tree(cabs, crel, l);
    }
    closedir(d);
}

// copy <src> <dst-folder>: puts a copy of src inside dst-folder.
// Like the first version this runs cp on the shared disk, so it assumes all
// storage servers run on the same machine.
static void do_copy(char *src, char *dst, char *resp, size_t cap)
{
    if (normalize_path(src) < 0 || normalize_path(dst) < 0)
    {
        snprintf(resp, cap, "ERR Invalid path");
        return;
    }
    int s1 = lookup(src), s2 = lookup(dst);
    if (s1 < 0)
    {
        snprintf(resp, cap, "ERR Source path does not exist or is inaccessible.");
        return;
    }
    if (s2 < 0)
    {
        snprintf(resp, cap, "ERR Destination path does not exist or is inaccessible.");
        return;
    }
    char abs_src[PATH_MAX + MAX_PATH_LEN], abs_dst[PATH_MAX + MAX_PATH_LEN], abs_new[2 * PATH_MAX];
    char newpath[2 * MAX_PATH_LEN];
    fs_path(SS[s1].root, src, abs_src, sizeof(abs_src));
    fs_path(SS[s2].root, dst, abs_dst, sizeof(abs_dst));
    struct stat st;
    if (stat(abs_dst, &st) < 0 || !S_ISDIR(st.st_mode))
    {
        snprintf(resp, cap, "ERR Destination must be an existing folder");
        return;
    }
    if (stat(abs_src, &st) < 0)
    {
        snprintf(resp, cap, "ERR Source path does not exist");
        return;
    }
    int is_dir = S_ISDIR(st.st_mode);
    snprintf(newpath, sizeof(newpath), "%s/%s", dst, base_name(src));
    snprintf(abs_new, sizeof(abs_new), "%s/%s", abs_dst, base_name(src));
    if (strlen(newpath) >= MAX_PATH_LEN || lookup(newpath) >= 0)
    {
        snprintf(resp, cap, "ERR %s already exists", newpath);
        return;
    }
    if (is_dir && strncmp(abs_new, abs_src, strlen(abs_src)) == 0 && abs_new[strlen(abs_src)] == '/')
    {
        snprintf(resp, cap, "ERR Cannot copy a folder into itself");
        return;
    }

    char *argv[] = {"cp", "-r", abs_src, abs_new, NULL};
    pid_t pid;
    int status = 0;
    if (posix_spawnp(&pid, "cp", NULL, NULL, argv, environ) != 0 || waitpid(pid, &status, 0) < 0 ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
    {
        snprintf(resp, cap, "ERR Error copying %s", is_dir ? "folder" : "file");
        return;
    }

    struct PathList l = {0};
    pl_add(&l, newpath);
    if (is_dir)
        collect_tree(abs_new, newpath, &l);
    pthread_mutex_lock(&ns_lock);
    for (int i = 0; i < l.n; i++)
    {
        if (normalize_path(l.v[i]) == 0)
            insert(trie, l.v[i], s2);
        free(l.v[i]);
    }
    pthread_mutex_unlock(&ns_lock);
    snprintf(resp, cap, "OK %s copied successfully to %s (%d entries)", is_dir ? "Folder" : "File", newpath, l.n);
    free(l.v);
}

// ---------------------------------------------------------------- clients

static void *handle_client(void *arg)
{
    int fd = *(int *)arg;
    free(arg);
    send_msg(fd, "Hi client");
    char buf[MAX_MSG + 1], resp[MAX_MSG];

    while (recv_msg(fd, buf, sizeof(buf)) >= 0)
    {
        LOG("Client: %s\n", buf);
        char *save = NULL;
        char *cmd = strtok_r(buf, " ", &save);
        char *a1 = strtok_r(NULL, " ", &save);
        char *a2 = strtok_r(NULL, " ", &save);
        char path[MAX_PATH_LEN];

        if (!cmd)
        {
            snprintf(resp, sizeof(resp), "ERR No command given");
        }
        else if (strcmp(cmd, "stats") == 0)
        {
            pthread_mutex_lock(&ns_lock);
            long h = lruCache->hits, m = lruCache->misses;
            snprintf(resp, sizeof(resp), "OK hits=%ld misses=%ld hit_rate=%.1f%% trie_nodes=%ld storage_servers=%d",
                     h, m, h + m ? 100.0 * h / (h + m) : 0.0, trie_node_count, num_ss);
            pthread_mutex_unlock(&ns_lock);
        }
        else if (strcmp(cmd, "copy") == 0)
        {
            if (!a1 || !a2)
                snprintf(resp, sizeof(resp), "ERR usage: copy <source> <destination-folder>");
            else
                do_copy(a1, a2, resp, sizeof(resp));
        }
        else if (!a1 || strlen(a1) >= sizeof(path))
        {
            snprintf(resp, sizeof(resp), "ERR Missing or invalid path");
        }
        else
        {
            strcpy(path, a1);
            if (normalize_path(path) < 0)
                snprintf(resp, sizeof(resp), "ERR Invalid path");
            else if (strcmp(cmd, "read") == 0 || strcmp(cmd, "write") == 0 || strcmp(cmd, "get_info") == 0)
            {
                int ss = lookup(path);
                if (ss < 0)
                    snprintf(resp, sizeof(resp), "ERR Path does not exist or is inaccessible.");
                else if (!is_alive(ss))
                    snprintf(resp, sizeof(resp), "ERR Storage server is currently offline");
                else
                    snprintf(resp, sizeof(resp), "SS %s %d", SS[ss].ip, SS[ss].cport);
            }
            else if (strcmp(cmd, "create") == 0)
            {
                char parent[MAX_PATH_LEN], req[MAX_MSG];
                parent_path(path, parent, sizeof(parent));
                int ss;
                if (lookup(path) >= 0)
                    snprintf(resp, sizeof(resp), "ERR File/Folder already exists.");
                else if ((ss = lookup(parent)) < 0)
                    snprintf(resp, sizeof(resp), "ERR Path does not exist or is inaccessible.");
                else
                {
                    snprintf(req, sizeof(req), "create %s", path);
                    if (ss_request(ss, req, resp, sizeof(resp)) == 0 && strncmp(resp, "OK", 2) == 0)
                    {
                        pthread_mutex_lock(&ns_lock);
                        insert(trie, path, ss);
                        insertLRUCache(lruCache, path, ss);
                        pthread_mutex_unlock(&ns_lock);
                    }
                }
            }
            else if (strcmp(cmd, "delete") == 0)
            {
                char req[MAX_MSG];
                int ss = lookup(path);
                if (strcmp(path, ".") == 0)
                    snprintf(resp, sizeof(resp), "ERR Refusing to delete the root");
                else if (ss < 0)
                    snprintf(resp, sizeof(resp), "ERR Path does not exist or is inaccessible.");
                else
                {
                    snprintf(req, sizeof(req), "delete %s", path);
                    if (ss_request(ss, req, resp, sizeof(resp)) == 0 && strncmp(resp, "OK", 2) == 0)
                    {
                        pthread_mutex_lock(&ns_lock);
                        deletion(trie, path);
                        deleteLRUCache(lruCache, path);
                        pthread_mutex_unlock(&ns_lock);
                    }
                }
            }
            else
                snprintf(resp, sizeof(resp), "ERR Invalid command");
        }
        if (send_msg(fd, resp) < 0)
            break;
    }
    close(fd);
    long left = __atomic_sub_fetch(&clients_connected, 1, __ATOMIC_RELAXED);
    LOG("Client disconnected (%ld connected)\n", left);
    return NULL;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    int lru_capacity = 5, ss_port = NM_SS_PORT, cl_port = NM_CLIENT_PORT;
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-q") == 0)
            quiet = 1;
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc)
            lru_capacity = atoi(argv[++i]);
        else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc)
            ss_port = atoi(argv[++i]);
        else if (strcmp(argv[i], "-P") == 0 && i + 1 < argc)
            cl_port = atoi(argv[++i]);
        else
        {
            fprintf(stderr, "usage: %s [-q] [-c lru-capacity] [-p ss-port] [-P client-port]\n", argv[0]);
            return 1;
        }
    }

    trie = getNewTrieNode();
    lruCache = createLRUCache(lru_capacity);
    for (int i = 0; i < MAX_SS; i++)
    {
        pthread_mutex_init(&SS[i].io_lock, NULL);
        SS[i].sock = -1;
    }

    int ss_fd = tcp_listen(ss_port, 64);
    int cl_fd = tcp_listen(cl_port, 1024);
    if (ss_fd < 0 || cl_fd < 0)
    {
        perror("Error binding naming server ports");
        return 1;
    }
    pthread_t t1, t2;
    pthread_create(&t1, NULL, ss_accept_thread, &ss_fd);
    pthread_create(&t2, NULL, monitor_thread, NULL);
    printf("Naming server: storage servers on port %d, clients on port %d, LRU cache size %d\n", ss_port, cl_port,
           lru_capacity);
    fflush(stdout);

    for (;;)
    {
        int fd = tcp_accept(cl_fd);
        if (fd < 0)
            continue;
        int *p = malloc(sizeof(int)); // each thread gets its own copy of the socket
        *p = fd;
        pthread_t t;
        if (pthread_create(&t, NULL, handle_client, p) == 0)
        {
            pthread_detach(t);
            long now = __atomic_add_fetch(&clients_connected, 1, __ATOMIC_RELAXED);
            LOG("Client connected (%ld connected)\n", now);
        }
        else
        {
            close(fd);
            free(p);
        }
    }
}
