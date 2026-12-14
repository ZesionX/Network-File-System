// cli.c - interactive client
//
// Usage: ./c [-n naming-server-ip] [-P naming-server-port]
//
// Commands:
//   create <path>      delete <path>       read <path>
//   write <path>       get_info <path>     copy <source> <destination-folder>
//   stats              help                exit
//
// Fixes over the first version: the storage server's address comes straight
// from the naming server (no more typing the port by hand), reads and writes
// work for any file size, and copy takes both paths on one line (it still
// prompts for them if you type just "copy").

#include "common.h"

static char nm_ip[64] = NM_DEFAULT_IP;
static int nm_port = NM_CLIENT_PORT;

// Ask the naming server where path lives and connect there.
static int connect_to_owner(int nm, const char *cmd, const char *path)
{
    char resp[MAX_MSG + 1], ip[64];
    int port;
    if (send_fmt(nm, "%s %s", cmd, path) < 0 || recv_msg(nm, resp, sizeof(resp)) < 0)
    {
        printf("Lost connection to the naming server\n");
        exit(1);
    }
    if (sscanf(resp, "SS %63s %d", ip, &port) != 2)
    {
        printf("Naming Server: %s\n", resp);
        return -1;
    }
    int fd = tcp_connect(ip, port);
    if (fd < 0)
        printf("Could not connect to storage server %s:%d\n", ip, port);
    return fd;
}

static void do_read(int nm, const char *path)
{
    int fd = connect_to_owner(nm, "read", path);
    if (fd < 0)
        return;
    char resp[MAX_MSG + 1];
    long long size;
    if (send_fmt(fd, "read %s", path) == 0 && recv_msg(fd, resp, sizeof(resp)) >= 0)
    {
        if (sscanf(resp, "OK %lld", &size) == 1)
        {
            fflush(stdout);
            stream_sock_to_file(STDOUT_FILENO, fd, (uint64_t)size);
            printf("\n[%lld bytes]\n", size);
        }
        else
            printf("Storage Server: %s\n", resp);
    }
    close(fd);
}

static void do_write(int nm, const char *path)
{
    int fd = connect_to_owner(nm, "write", path);
    if (fd < 0)
        return;
    char text[MAX_MSG];
    printf("Enter what you want to write: ");
    fflush(stdout);
    if (!fgets(text, sizeof(text), stdin))
        text[0] = '\0';
    size_t n = strlen(text);
    if (n > 0 && text[n - 1] == '\n')
        text[--n] = '\0';

    char resp[MAX_MSG + 1];
    if (send_fmt(fd, "write %s %zu", path, n) == 0 && recv_msg(fd, resp, sizeof(resp)) >= 0)
    {
        if (strcmp(resp, "Send text") == 0)
        {
            if (write_full(fd, text, n) == 0 && recv_msg(fd, resp, sizeof(resp)) >= 0)
                printf("Storage Server: %s\n", resp);
        }
        else
            printf("Storage Server: %s\n", resp);
    }
    close(fd);
}

static void do_info(int nm, const char *path)
{
    int fd = connect_to_owner(nm, "get_info", path);
    if (fd < 0)
        return;
    char resp[MAX_MSG + 1], perms[16], type[16];
    long long size;
    if (send_fmt(fd, "get_info %s", path) == 0 && recv_msg(fd, resp, sizeof(resp)) >= 0)
    {
        if (sscanf(resp, "OK %lld %15s %15s", &size, perms, type) == 3)
            printf("Size: %lld bytes, Permissions: %s, Type: %s\n", size, perms, type);
        else
            printf("Storage Server: %s\n", resp);
    }
    close(fd);
}

static void ask_nm(int nm, const char *line)
{
    char resp[MAX_MSG + 1];
    if (send_msg(nm, line) < 0 || recv_msg(nm, resp, sizeof(resp)) < 0)
    {
        printf("Lost connection to the naming server\n");
        exit(1);
    }
    printf("Naming Server: %s\n", resp);
}

static void help(void)
{
    printf("Commands:\n"
           "  create <path>                  create a file (name has a '.') or folder\n"
           "  delete <path>                  delete a file, or a folder and everything in it\n"
           "  read <path>                    print a file\n"
           "  write <path>                   replace a file's contents with one line of text\n"
           "  get_info <path>                size, permissions and type\n"
           "  copy <source> <dest-folder>    copy a file or folder into a folder\n"
           "  stats                          naming server cache statistics\n"
           "  exit\n");
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc)
            snprintf(nm_ip, sizeof(nm_ip), "%s", argv[++i]);
        else if (strcmp(argv[i], "-P") == 0 && i + 1 < argc)
            nm_port = atoi(argv[++i]);
    }

    int nm = tcp_connect(nm_ip, nm_port);
    if (nm < 0)
    {
        perror("Error connecting to the naming server");
        return 1;
    }
    char buf[MAX_MSG + 1];
    if (recv_msg(nm, buf, sizeof(buf)) >= 0)
        printf("Server: %s\n", buf);
    help();

    char line[MAX_MSG];
    for (;;)
    {
        printf("> ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin))
            break;
        strip_newline(line);
        char copy[MAX_MSG];
        strcpy(copy, line);
        char *save = NULL;
        char *cmd = strtok_r(copy, " ", &save);
        char *a1 = strtok_r(NULL, " ", &save);
        char *a2 = strtok_r(NULL, " ", &save);
        if (!cmd)
            continue;

        char path[MAX_PATH_LEN];
        if (a1)
        {
            snprintf(path, sizeof(path), "%s", a1);
            if (strcmp(cmd, "copy") != 0 && normalize_path(path) < 0)
            {
                printf("Invalid path\n");
                continue;
            }
        }

        if (strcmp(cmd, "exit") == 0 || strcmp(cmd, "quit") == 0)
            break;
        else if (strcmp(cmd, "help") == 0)
            help();
        else if (strcmp(cmd, "stats") == 0)
            ask_nm(nm, "stats");
        else if (strcmp(cmd, "copy") == 0)
        {
            char src[MAX_PATH_LEN], dst[MAX_PATH_LEN];
            if (a1 && a2)
            {
                snprintf(src, sizeof(src), "%s", a1);
                snprintf(dst, sizeof(dst), "%s", a2);
            }
            else
            {
                printf("Enter the source path: ");
                fflush(stdout);
                if (!fgets(src, sizeof(src), stdin))
                    break;
                printf("Enter the destination folder: ");
                fflush(stdout);
                if (!fgets(dst, sizeof(dst), stdin))
                    break;
                strip_newline(src);
                strip_newline(dst);
            }
            char req[MAX_MSG];
            snprintf(req, sizeof(req), "copy %s %s", src, dst);
            ask_nm(nm, req);
        }
        else if (!a1)
            printf("Missing path. Type help for the commands.\n");
        else if (strcmp(cmd, "create") == 0 || strcmp(cmd, "delete") == 0)
        {
            char req[MAX_MSG];
            snprintf(req, sizeof(req), "%s %s", cmd, path);
            ask_nm(nm, req);
        }
        else if (strcmp(cmd, "read") == 0)
            do_read(nm, path);
        else if (strcmp(cmd, "write") == 0)
            do_write(nm, path);
        else if (strcmp(cmd, "get_info") == 0)
            do_info(nm, path);
        else
            printf("Invalid command. Type help for the commands.\n");
    }
    close(nm);
    return 0;
}
