// ss.c - Storage Server
//
// Usage:
//   ./ss                                   interactive setup (as before)
//   ./ss <client-port> <root-dir> [path ...] [-n nm-ip] [-p nm-port] [-i my-ip] [-q]
//
// With no paths, every file and folder under root-dir is registered.
// The server listens for clients on <client-port>, registers with the naming
// server, then carries out the create/delete requests the naming server
// forwards. If the naming server goes away it keeps retrying and registers
// again, so storage servers can leave and rejoin at any time.

#include "common.h"
#include "fileops.c"
#include <dirent.h>
#include <sys/stat.h>
#include <limits.h>

static char root[PATH_MAX];
static char nm_ip[64] = NM_DEFAULT_IP;
static int nm_port = NM_SS_PORT;
static char my_ip[64] = "127.0.0.1";
static int client_port = 0;
static int quiet = 0;

static char **paths = NULL;
static int npaths = 0, paths_cap = 0;

#define LOG(...)                      \
    do                                \
    {                                 \
        if (!quiet)                   \
        {                             \
            printf(__VA_ARGS__);      \
            fflush(stdout);           \
        }                             \
    } while (0)

static void add_path(const char *p)
{
    if (npaths == paths_cap)
    {
        paths_cap = paths_cap ? paths_cap * 2 : 64;
        paths = realloc(paths, (size_t)paths_cap * sizeof(char *));
    }
    paths[npaths++] = strdup(p);
}

static void scan_dir(const char *abs, const char *rel)
{
    DIR *d = opendir(abs);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
    {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0 || strstr(e->d_name, ".~tmp."))
            continue;
        char crel[MAX_PATH_LEN], cabs[PATH_MAX];
        if (snprintf(crel, sizeof(crel), "%s/%s", rel, e->d_name) >= (int)sizeof(crel) ||
            snprintf(cabs, sizeof(cabs), "%s/%s", abs, e->d_name) >= (int)sizeof(cabs))
            continue;
        if (normalize_path(crel) < 0)
            continue;
        add_path(crel);
        struct stat st;
        if (lstat(cabs, &st) == 0 && S_ISDIR(st.st_mode))
            scan_dir(cabs, crel);
    }
    closedir(d);
}

static void *client_conn_thread(void *arg)
{
    int fd = *(int *)arg;
    free(arg);
    serve_client_conn(fd, root, 0);
    return NULL;
}

static void *client_accept_thread(void *arg)
{
    int lfd = *(int *)arg;
    for (;;)
    {
        int fd = tcp_accept(lfd);
        if (fd < 0)
            continue;
        int *p = malloc(sizeof(int)); // each thread gets its own copy of the socket
        *p = fd;
        pthread_t t;
        if (pthread_create(&t, NULL, client_conn_thread, p) != 0)
        {
            close(fd);
            free(p);
            continue;
        }
        pthread_detach(t);
    }
    return NULL;
}

static int register_with_nm(void)
{
    int fd = tcp_connect(nm_ip, nm_port);
    if (fd < 0)
        return -1;
    if (send_fmt(fd, "REGISTER %d %s %d %s", client_port, my_ip, npaths, root) < 0)
        goto fail;
    for (int i = 0; i < npaths; i++)
        if (send_msg(fd, paths[i]) < 0)
            goto fail;
    char resp[MAX_MSG];
    if (recv_msg(fd, resp, sizeof(resp)) < 0 || strncmp(resp, "OK", 2) != 0)
        goto fail;
    LOG("Registered with naming server %s:%d (%s), %d paths\n", nm_ip, nm_port, resp, npaths);
    return fd;
fail:
    close(fd);
    return -1;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    file_locks_init();

    int positional = 0;
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc)
            snprintf(nm_ip, sizeof(nm_ip), "%s", argv[++i]);
        else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc)
            nm_port = atoi(argv[++i]);
        else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc)
            snprintf(my_ip, sizeof(my_ip), "%s", argv[++i]);
        else if (strcmp(argv[i], "-q") == 0)
            quiet = 1;
        else if (positional == 0)
        {
            client_port = atoi(argv[i]);
            positional++;
        }
        else if (positional == 1)
        {
            if (!realpath(argv[i], root))
            {
                perror("root directory");
                return 1;
            }
            positional++;
        }
        else
        {
            char p[MAX_PATH_LEN];
            snprintf(p, sizeof(p), "%s", argv[i]);
            if (normalize_path(p) == 0)
                add_path(p);
            else
                fprintf(stderr, "Skipping invalid path %s\n", argv[i]);
        }
    }

    if (positional == 0)
    {
        // interactive setup, like the first version
        printf("Enter the Client Communication Port Number: ");
        fflush(stdout);
        if (scanf("%d", &client_port) != 1)
            return 1;
        int c;
        while ((c = getchar()) != '\n' && c != EOF)
            ;
        if (!getcwd(root, sizeof(root)))
            return 1;
        printf("Enter the accessible paths, one per line, and STOP when done\n"
               "(STOP straight away registers everything under %s):\n",
               root);
        char line[MAX_PATH_LEN];
        while (fgets(line, sizeof(line), stdin))
        {
            strip_newline(line);
            if (strcmp(line, "STOP") == 0)
                break;
            if (line[0] == '\0')
                continue;
            if (normalize_path(line) == 0)
                add_path(line);
            else
                printf("Invalid path, skipped\n");
        }
    }
    else if (positional < 2)
    {
        fprintf(stderr, "usage: %s <client-port> <root-dir> [path ...] [-n nm-ip] [-p nm-port] [-i my-ip] [-q]\n", argv[0]);
        return 1;
    }

    int scan_mode = (npaths == 0);

    int lfd = tcp_listen(client_port, 1024);
    if (lfd < 0)
    {
        perror("Error binding client port");
        return 1;
    }
    pthread_t acc;
    pthread_create(&acc, NULL, client_accept_thread, &lfd);
    LOG("Storage server serving %s, clients on %s:%d\n", root, my_ip, client_port);

    for (;;)
    {
        if (scan_mode)
        {
            // rescan on every (re)registration so files created since the
            // last one are announced too
            for (int i = 0; i < npaths; i++)
                free(paths[i]);
            npaths = 0;
            scan_dir(root, ".");
        }
        int fd = register_with_nm();
        if (fd < 0)
        {
            LOG("Naming server not reachable, retrying...\n");
            sleep(1);
            continue;
        }
        char req[MAX_MSG + 1], resp[MAX_MSG];
        while (recv_msg(fd, req, sizeof(req)) >= 0)
        {
            LOG("Naming server: %s\n", req);
            handle_meta(root, req, resp, sizeof(resp));
            LOG("  -> %s\n", resp);
            if (send_msg(fd, resp) < 0)
                break;
        }
        close(fd);
        LOG("Lost connection to naming server, reconnecting...\n");
        sleep(1);
    }
}
