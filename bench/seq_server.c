// seq_server.c - baseline for the benchmarks: a single-threaded, sequential
// file server. One process, one thread, one connection at a time, running
// exactly the same file-handling code (fileops.c) as the storage servers.
//
// Usage: ./seq_server <port> <root-dir>

#include "../working/fileops.c"

int main(int argc, char **argv)
{
    if (argc != 3)
    {
        fprintf(stderr, "usage: %s <port> <root-dir>\n", argv[0]);
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    file_locks_init();
    static char root[PATH_MAX];
    if (!realpath(argv[2], root))
    {
        perror("root");
        return 1;
    }
    int lfd = tcp_listen(atoi(argv[1]), 4096);
    if (lfd < 0)
    {
        perror("listen");
        return 1;
    }
    for (;;)
    {
        int fd = tcp_accept(lfd);
        if (fd >= 0)
            serve_client_conn(fd, root, 1);
    }
}
