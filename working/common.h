// common.h - shared networking, framing and path helpers for the NFS
//
// Every control message is framed as a 4-byte big-endian length followed by
// that many bytes of text, so a message is never split or merged by TCP.
// Bulk file data is sent as an 8-byte big-endian length followed by raw bytes.

#ifndef NFS_COMMON_H
#define NFS_COMMON_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>

#define NM_DEFAULT_IP "127.0.0.1"
#define NM_SS_PORT 4407     // naming server port for storage servers
#define NM_CLIENT_PORT 4474 // naming server port for clients
#define MAX_MSG 8192        // largest control message
#define MAX_PATH_LEN 512
#define CHUNK_SIZE 65536

static inline int write_full(int fd, const void *buf, size_t n)
{
    const char *p = (const char *)buf;
    while (n > 0)
    {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static inline int read_full(int fd, void *buf, size_t n)
{
    char *p = (char *)buf;
    while (n > 0)
    {
        ssize_t r = recv(fd, p, n, 0);
        if (r < 0)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (r == 0)
            return -1; // peer closed
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

// Send one framed text message (header and body in a single write).
static inline int send_msg(int fd, const char *s)
{
    size_t n = strlen(s);
    if (n > MAX_MSG)
        return -1;
    char frame[4 + MAX_MSG];
    uint32_t hdr = htonl((uint32_t)n);
    memcpy(frame, &hdr, 4);
    memcpy(frame + 4, s, n);
    return write_full(fd, frame, 4 + n);
}

static inline int send_fmt(int fd, const char *fmt, ...)
{
    char buf[MAX_MSG + 1];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0 || n > MAX_MSG)
        return -1;
    return send_msg(fd, buf);
}

// Receive one framed message into buf (always NUL-terminated).
// Returns its length, or -1 on error / disconnect / oversized message.
static inline int recv_msg(int fd, char *buf, size_t cap)
{
    uint32_t hdr;
    if (read_full(fd, &hdr, 4) < 0)
        return -1;
    uint32_t n = ntohl(hdr);
    if (n >= cap)
        return -1;
    if (read_full(fd, buf, n) < 0)
        return -1;
    buf[n] = '\0';
    return (int)n;
}

static inline int send_u64(int fd, uint64_t v)
{
    unsigned char b[8];
    for (int i = 7; i >= 0; i--)
    {
        b[i] = (unsigned char)(v & 0xff);
        v >>= 8;
    }
    return write_full(fd, b, 8);
}

static inline int recv_u64(int fd, uint64_t *v)
{
    unsigned char b[8];
    if (read_full(fd, b, 8) < 0)
        return -1;
    uint64_t x = 0;
    for (int i = 0; i < 8; i++)
        x = (x << 8) | b[i];
    *v = x;
    return 0;
}

// Copy exactly `size` bytes from file descriptor `in` to socket `out`.
static inline int stream_file_to_sock(int out, int in, uint64_t size)
{
    char *buf = malloc(CHUNK_SIZE);
    if (!buf)
        return -1;
    int rc = 0;
    while (size > 0)
    {
        size_t want = size < CHUNK_SIZE ? (size_t)size : CHUNK_SIZE;
        ssize_t r = read(in, buf, want);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0 || write_full(out, buf, (size_t)r) < 0)
        {
            rc = -1;
            break;
        }
        size -= (uint64_t)r;
    }
    free(buf);
    return rc;
}

// Copy exactly `size` bytes from socket `in` to file descriptor `out`
// (out < 0 means read and discard).
static inline int stream_sock_to_file(int out, int in, uint64_t size)
{
    char *buf = malloc(CHUNK_SIZE);
    if (!buf)
        return -1;
    int rc = 0;
    while (size > 0)
    {
        size_t want = size < CHUNK_SIZE ? (size_t)size : CHUNK_SIZE;
        ssize_t r = recv(in, buf, want, 0);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
        {
            rc = -1;
            break;
        }
        if (out >= 0)
        {
            const char *p = buf;
            ssize_t left = r;
            while (left > 0)
            {
                ssize_t w = write(out, p, (size_t)left);
                if (w < 0 && errno == EINTR)
                    continue;
                if (w <= 0)
                {
                    rc = -1;
                    break;
                }
                p += w;
                left -= w;
            }
            if (rc < 0)
                break;
        }
        size -= (uint64_t)r;
    }
    free(buf);
    return rc;
}

static inline void set_nodelay(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

static inline int tcp_connect(const char *ip, int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &a.sin_addr) != 1 ||
        connect(fd, (struct sockaddr *)&a, sizeof(a)) < 0)
    {
        close(fd);
        return -1;
    }
    set_nodelay(fd);
    return fd;
}

static inline int tcp_listen(int port, int backlog)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = INADDR_ANY;
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, backlog) < 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

static inline int tcp_accept(int lfd)
{
    for (;;)
    {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0 && (errno == EINTR || errno == ECONNABORTED))
            continue;
        if (fd >= 0)
            set_nodelay(fd);
        return fd;
    }
}

static inline double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static inline void strip_newline(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
}

// Normalise a user path in place to the "./a/b" form used by the namespace.
// Returns 0 if the path is acceptable, -1 if it is not (too long, contains
// "..", control characters or spaces).
static inline int normalize_path(char *p)
{
    strip_newline(p);
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/')
        p[--n] = '\0';
    if (n == 0)
        return -1;
    if (strcmp(p, ".") != 0 && strncmp(p, "./", 2) != 0)
    {
        if (n + 2 >= MAX_PATH_LEN)
            return -1;
        memmove(p + 2, p, n + 1);
        p[0] = '.';
        p[1] = '/';
        n += 2;
    }
    if (n >= MAX_PATH_LEN)
        return -1;
    for (size_t i = 0; i < n; i++)
    {
        unsigned char c = (unsigned char)p[i];
        if (c <= 32 || c > 126)
            return -1;
    }
    // reject ".." components so a client can never escape a server's root
    const char *s = p;
    while ((s = strstr(s, "..")) != NULL)
    {
        int start = (s == p) || s[-1] == '/';
        int end = s[2] == '\0' || s[2] == '/';
        if (start && end)
            return -1;
        s += 2;
    }
    return 0;
}

// "./a/b" -> "./a", "./a" -> "."
static inline void parent_path(const char *p, char *out, size_t cap)
{
    snprintf(out, cap, "%s", p);
    char *slash = strrchr(out, '/');
    if (slash == NULL || slash == out + 1)
        snprintf(out, cap, ".");
    else
        *slash = '\0';
}

static inline const char *base_name(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

// The project's naming rule: a name with a '.' is a file, otherwise a folder.
static inline int looks_like_dir(const char *p)
{
    return strchr(base_name(p), '.') == NULL;
}

// Join a server root directory and a namespace path ("./a/b") into an
// absolute filesystem path.
static inline int fs_path(const char *root, const char *p, char *out, size_t cap)
{
    const char *rest = p + 1; // drop the leading '.'
    int n = snprintf(out, cap, "%s%s", root, rest);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

#endif
