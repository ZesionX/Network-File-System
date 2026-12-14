// fileops.c - file operations performed by a storage server
//
// Shared by ss.c and by the single-threaded baseline server used in the
// benchmarks, so both run exactly the same file-handling code.
//
// Fixes over the first version:
//  - no chdir(): every operation builds an absolute path from the server's
//    root, so concurrent threads can no longer act in the wrong directory
//  - reader-writer locks striped by path hash: reads share, writes exclude
//  - writes go to a temporary file that is renamed into place, so a reader
//    sees either the old contents or the new ones, never a mix
//  - reads and writes stream any file size instead of stopping at 1 KB

#include "common.h"
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <sys/stat.h>

#define NUM_FILE_LOCKS 256

static pthread_rwlock_t file_locks[NUM_FILE_LOCKS];
static unsigned long tmp_counter = 0;

static void file_locks_init(void)
{
    for (int i = 0; i < NUM_FILE_LOCKS; i++)
        pthread_rwlock_init(&file_locks[i], NULL);
}

static pthread_rwlock_t *lock_for(const char *path)
{
    unsigned int h = 0;
    for (const char *p = path; *p; p++)
        h = h * 31 + (unsigned char)*p;
    return &file_locks[h % NUM_FILE_LOCKS];
}

static void perm_string(mode_t m, char out[10])
{
    const char *f = "rwxrwxrwx";
    const mode_t bits[9] = {S_IRUSR, S_IWUSR, S_IXUSR, S_IRGRP, S_IWGRP, S_IXGRP, S_IROTH, S_IWOTH, S_IXOTH};
    for (int i = 0; i < 9; i++)
        out[i] = (m & bits[i]) ? f[i] : '-';
    out[9] = '\0';
}

// ---- metadata operations (sent by the naming server) ----

static int fs_create(const char *root, const char *path, char *resp, size_t cap)
{
    char abs[PATH_MAX + MAX_PATH_LEN];
    if (strcmp(path, ".") == 0 || fs_path(root, path, abs, sizeof(abs)) < 0)
    {
        snprintf(resp, cap, "ERR Invalid path");
        return -1;
    }
    pthread_rwlock_t *l = lock_for(path);
    pthread_rwlock_wrlock(l);
    int rc;
    if (looks_like_dir(path))
        rc = mkdir(abs, 0777);
    else
    {
        int fd = open(abs, O_WRONLY | O_CREAT | O_EXCL, 0644);
        rc = fd < 0 ? -1 : 0;
        if (fd >= 0)
            close(fd); // the first version leaked this descriptor
    }
    int err = errno;
    pthread_rwlock_unlock(l);
    if (rc < 0)
    {
        snprintf(resp, cap, "ERR Error creating file: %s", strerror(err));
        return -1;
    }
    snprintf(resp, cap, "OK File/folder created successfully!");
    return 0;
}

static int rm_entry(const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftwbuf)
{
    (void)sb;
    (void)typeflag;
    (void)ftwbuf;
    return remove(fpath);
}

static int fs_delete(const char *root, const char *path, char *resp, size_t cap)
{
    char abs[PATH_MAX + MAX_PATH_LEN];
    if (strcmp(path, ".") == 0 || fs_path(root, path, abs, sizeof(abs)) < 0)
    {
        snprintf(resp, cap, "ERR Refusing to delete the root");
        return -1;
    }
    pthread_rwlock_t *l = lock_for(path);
    pthread_rwlock_wrlock(l);
    struct stat st;
    int rc;
    if (lstat(abs, &st) < 0)
        rc = -1;
    else if (S_ISDIR(st.st_mode))
        rc = nftw(abs, rm_entry, 32, FTW_DEPTH | FTW_PHYS);
    else
        rc = unlink(abs);
    int err = errno;
    pthread_rwlock_unlock(l);
    if (rc < 0)
    {
        snprintf(resp, cap, "ERR Error deleting file: %s", strerror(err));
        return -1;
    }
    snprintf(resp, cap, "OK File/folder deleted successfully!");
    return 0;
}

// Handle "create <path>" or "delete <path>". Writes the reply into resp.
static void handle_meta(const char *root, char *line, char *resp, size_t cap)
{
    char *save = NULL;
    char *cmd = strtok_r(line, " ", &save);
    char *arg = strtok_r(NULL, " ", &save);
    char path[MAX_PATH_LEN];
    if (!cmd || !arg || strlen(arg) >= sizeof(path))
    {
        snprintf(resp, cap, "ERR Malformed request");
        return;
    }
    strcpy(path, arg);
    if (normalize_path(path) < 0)
    {
        snprintf(resp, cap, "ERR Invalid path");
        return;
    }
    if (strcmp(cmd, "create") == 0)
        fs_create(root, path, resp, cap);
    else if (strcmp(cmd, "delete") == 0)
        fs_delete(root, path, resp, cap);
    else
        snprintf(resp, cap, "ERR Invalid command");
}

// ---- data operations (sent by clients) ----

static int op_read(int fd, const char *root, const char *path)
{
    char abs[PATH_MAX + MAX_PATH_LEN];
    if (fs_path(root, path, abs, sizeof(abs)) < 0)
        return send_msg(fd, "ERR Path too long");
    pthread_rwlock_t *l = lock_for(path);
    pthread_rwlock_rdlock(l);
    int f = open(abs, O_RDONLY);
    struct stat st;
    int ok = f >= 0 && fstat(f, &st) == 0 && S_ISREG(st.st_mode);
    pthread_rwlock_unlock(l); // the open descriptor keeps this version of the file
    if (!ok)
    {
        if (f >= 0)
            close(f);
        return send_msg(fd, "ERR File not found");
    }
    int rc = send_fmt(fd, "OK %lld", (long long)st.st_size);
    if (rc == 0)
        rc = stream_file_to_sock(fd, f, (uint64_t)st.st_size);
    close(f);
    return rc;
}

static int op_write(int fd, const char *root, const char *path, uint64_t size)
{
    char abs[PATH_MAX + MAX_PATH_LEN], tmp[PATH_MAX + MAX_PATH_LEN + 64];
    if (fs_path(root, path, abs, sizeof(abs)) < 0)
        return send_msg(fd, "ERR Path too long");
    struct stat st;
    if (stat(abs, &st) < 0 || !S_ISREG(st.st_mode))
        return send_msg(fd, "ERR File not found");

#ifdef INPLACE_WRITES
    // Benchmark-only build (bench/ss_inplace): writes in place the way the
    // first version did (truncate, then write while holding only a write
    // lock), so the integrity test can compare it with temp-file + rename.
    {
        pthread_rwlock_t *wl = lock_for(path);
        pthread_rwlock_wrlock(wl);
        int wf = open(abs, O_WRONLY | O_TRUNC);
        int ok = wf >= 0 && send_msg(fd, "Send text") == 0 && stream_sock_to_file(wf, fd, size) == 0;
        if (wf >= 0)
            close(wf);
        pthread_rwlock_unlock(wl);
        if (!ok)
            return wf < 0 ? send_msg(fd, "ERR Could not open file for writing") : -1;
        return send_fmt(fd, "OK File written successfully (%llu bytes)", (unsigned long long)size);
    }
#endif
    unsigned long id = __atomic_fetch_add(&tmp_counter, 1, __ATOMIC_RELAXED);
    snprintf(tmp, sizeof(tmp), "%s.~tmp.%d.%lu", abs, (int)getpid(), id);
    int f = open(tmp, O_WRONLY | O_CREAT | O_EXCL, st.st_mode & 0777);
    if (f < 0)
        return send_msg(fd, "ERR Could not open file for writing");

    // same handshake as the first version: ask the client for the data
    if (send_msg(fd, "Send text") < 0 || stream_sock_to_file(f, fd, size) < 0)
    {
        close(f);
        unlink(tmp);
        return -1;
    }
    close(f);

    pthread_rwlock_t *l = lock_for(path);
    pthread_rwlock_wrlock(l);
    int rc = rename(tmp, abs);
    pthread_rwlock_unlock(l);
    if (rc < 0)
    {
        unlink(tmp);
        return send_msg(fd, "ERR Could not replace file");
    }
    return send_fmt(fd, "OK File written successfully (%llu bytes)", (unsigned long long)size);
}

static int op_info(int fd, const char *root, const char *path)
{
    char abs[PATH_MAX + MAX_PATH_LEN];
    if (fs_path(root, path, abs, sizeof(abs)) < 0)
        return send_msg(fd, "ERR Path too long");
    pthread_rwlock_t *l = lock_for(path);
    pthread_rwlock_rdlock(l);
    struct stat st;
    int rc = stat(abs, &st);
    pthread_rwlock_unlock(l);
    if (rc < 0)
        return send_msg(fd, "ERR File not found");
    char perms[10];
    perm_string(st.st_mode, perms);
    return send_fmt(fd, "OK %lld %s %s", (long long)st.st_size, perms, S_ISDIR(st.st_mode) ? "folder" : "file");
}

// Serve requests on one client connection until it closes.
// allow_meta: also accept create/delete (only the baseline server does this;
// in the real system those go through the naming server).
static void serve_client_conn(int fd, const char *root, int allow_meta)
{
    char buf[MAX_MSG + 1];
    while (recv_msg(fd, buf, sizeof(buf)) >= 0)
    {
        char line[MAX_MSG + 1];
        strcpy(line, buf);
        char *save = NULL;
        char *cmd = strtok_r(buf, " ", &save);
        char *arg = strtok_r(NULL, " ", &save);
        char *extra = strtok_r(NULL, " ", &save);
        char path[MAX_PATH_LEN];
        int rc = 0;

        if (!cmd || !arg || strlen(arg) >= sizeof(path))
            rc = send_msg(fd, "ERR Malformed request");
        else
        {
            strcpy(path, arg);
            if (normalize_path(path) < 0)
                rc = send_msg(fd, "ERR Invalid path");
            else if (strcmp(cmd, "read") == 0)
                rc = op_read(fd, root, path);
            else if (strcmp(cmd, "write") == 0)
                rc = extra ? op_write(fd, root, path, strtoull(extra, NULL, 10))
                           : send_msg(fd, "ERR Missing size");
            else if (strcmp(cmd, "get_info") == 0)
                rc = op_info(fd, root, path);
            else if (allow_meta && (strcmp(cmd, "create") == 0 || strcmp(cmd, "delete") == 0))
            {
                char resp[MAX_MSG];
                handle_meta(root, line, resp, sizeof(resp));
                rc = send_msg(fd, resp);
            }
            else
                rc = send_msg(fd, "ERR Invalid command");
        }
        if (rc < 0)
            break;
    }
    close(fd);
}
