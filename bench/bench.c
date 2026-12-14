// bench.c - closed-loop load generator for the NFS and the sequential baseline
//
// Each thread is one client issuing requests back to back. Every data request
// opens a fresh connection to the storage server, as the real client does.
//
//   --mode nfs|seq     nfs: ask the naming server, then talk to the storage server
//                      seq: talk straight to the single-threaded baseline server
//   --host IP --port N naming server (nfs) or baseline server (seq)
//   --op read|write|mix|info|lookup|meta
//   --threads N --duration S --warmup S --size BYTES
//   --paths FILE       one namespace path per line
//   --read-pct P       share of reads for --op mix (default 80)
//   --zipf S           skewed choice of files (0 = uniform)
//   --hot N            only use the first N paths
//   --verify           check every read's contents for torn writes
//   --init             write valid contents to every path once, then exit
//   --label TEXT       first column of the CSV output
//
// Output: one CSV line
//   label,mode,op,threads,size,ops,secs,ops_per_sec,mb_per_sec,p50_us,p95_us,p99_us,max_us,errors,verify_fail

#include "../working/common.h"
#include <math.h>

enum
{
    OP_READ,
    OP_WRITE,
    OP_MIX,
    OP_INFO,
    OP_LOOKUP,
    OP_META
};

static int mode_nfs = 1, op = OP_READ, nthreads = 1, read_pct = 80, verify = 0, do_init = 0;
static double duration = 5, warmup = 1, zipf_s = 0;
static size_t fsize = 4096;
static char host[64] = "127.0.0.1", label[64] = "run";
static int port = NM_CLIENT_PORT;
static char **paths;
static int npaths;
static double *zipf_cdf;

static volatile int stop_flag = 0, recording = 0;

struct targ
{
    int id;
    long ops, errors, vfail;
    uint64_t bytes;
    double *lat;
    long nlat, caplat;
    uint64_t rng;
    int nm;
    char *buf;
    long meta_seq;
};

static uint64_t xorshift(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *s = x;
}

static int pick(struct targ *t)
{
    double u = (double)(xorshift(&t->rng) >> 11) / 9007199254740992.0;
    if (!zipf_cdf)
        return (int)(u * npaths) % npaths;
    int lo = 0, hi = npaths - 1;
    while (lo < hi)
    {
        int mid = (lo + hi) / 2;
        if (zipf_cdf[mid] < u)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

// Contents written in --verify mode: "NFSBENCH" + 8-byte seed + bytes from the seed.
static void fill_payload(char *buf, size_t n, uint64_t seed)
{
    if (n < 16)
    {
        memset(buf, 'x', n);
        return;
    }
    memcpy(buf, "NFSBENCH", 8);
    memcpy(buf + 8, &seed, 8);
    uint64_t s = seed | 1;
    size_t i = 16;
    for (; i + 8 <= n; i += 8)
    {
        uint64_t v = xorshift(&s);
        memcpy(buf + i, &v, 8);
    }
    for (; i < n; i++)
        buf[i] = (char)(xorshift(&s) & 0xff);
}

static int check_payload(const char *buf, size_t n)
{
    if (n < 16)
        return 1;
    if (memcmp(buf, "NFSBENCH", 8) != 0)
        return 0;
    uint64_t seed;
    memcpy(&seed, buf + 8, 8);
    uint64_t s = seed | 1;
    size_t i = 16;
    for (; i + 8 <= n; i += 8)
    {
        uint64_t v = xorshift(&s);
        if (memcmp(buf + i, &v, 8) != 0)
            return 0;
    }
    for (; i < n; i++)
        if (buf[i] != (char)(xorshift(&s) & 0xff))
            return 0;
    return 1;
}

static void close_fast(int fd)
{
    // reset instead of FIN so hundreds of thousands of short connections do
    // not exhaust local ports with TIME_WAIT sockets
    struct linger lg = {1, 0};
    setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    close(fd);
}

static int nm_connect(void)
{
    int fd = tcp_connect(host, port);
    char buf[MAX_MSG + 1];
    if (fd >= 0 && recv_msg(fd, buf, sizeof(buf)) < 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

// Returns a connected socket to the server holding path, or -1.
static int open_data_conn(struct targ *t, const char *cmd, const char *path)
{
    if (!mode_nfs)
        return tcp_connect(host, port);
    if (t->nm < 0 && (t->nm = nm_connect()) < 0)
        return -1;
    char resp[MAX_MSG + 1], ip[64];
    int p;
    if (send_fmt(t->nm, "%s %s", cmd, path) < 0 || recv_msg(t->nm, resp, sizeof(resp)) < 0)
    {
        close(t->nm);
        t->nm = -1;
        return -1;
    }
    if (sscanf(resp, "SS %63s %d", ip, &p) != 2)
        return -1;
    return tcp_connect(ip, p);
}

static int do_read(struct targ *t, const char *path)
{
    int fd = open_data_conn(t, "read", path);
    if (fd < 0)
        return -1;
    char resp[MAX_MSG + 1] = "";
    long long size;
    int rc = -1;
    int got_header = send_fmt(fd, "read %s", path) == 0 && recv_msg(fd, resp, sizeof(resp)) >= 0 &&
                     sscanf(resp, "OK %lld", &size) == 1 && (size_t)size <= fsize;
    if (got_header && read_full(fd, t->buf, (size_t)size) != 0)
    {
        // the server announced the file but could not send all of it: the
        // file was cut short underneath it by a concurrent writer
        rc = verify ? -2 : -1;
    }
    else if (got_header)
    {
        rc = 0;
        t->bytes += (uint64_t)size;
        // a file shorter than what was written means we read it mid-write
        if (verify && ((size_t)size != fsize || !check_payload(t->buf, (size_t)size)))
            rc = -2;
    }
    else if (getenv("BENCH_DEBUG"))
        fprintf(stderr, "read error: %s\n", resp);
    close_fast(fd);
    return rc;
}

static int do_write(struct targ *t, const char *path)
{
    int fd = open_data_conn(t, "write", path);
    if (fd < 0)
        return -1;
    if (verify)
        fill_payload(t->buf, fsize, xorshift(&t->rng));
    char resp[MAX_MSG + 1] = "";
    int rc = -1;
    if (send_fmt(fd, "write %s %zu", path, fsize) == 0 && recv_msg(fd, resp, sizeof(resp)) >= 0 &&
        strcmp(resp, "Send text") == 0 && write_full(fd, t->buf, fsize) == 0 &&
        recv_msg(fd, resp, sizeof(resp)) >= 0 && strncmp(resp, "OK", 2) == 0)
    {
        rc = 0;
        t->bytes += fsize;
    }
    else if (getenv("BENCH_DEBUG"))
        fprintf(stderr, "write error: %s\n", resp);
    close_fast(fd);
    return rc;
}

static int do_info(struct targ *t, const char *path)
{
    int fd = open_data_conn(t, "get_info", path);
    if (fd < 0)
        return -1;
    char resp[MAX_MSG + 1];
    int rc = (send_fmt(fd, "get_info %s", path) == 0 && recv_msg(fd, resp, sizeof(resp)) >= 0 &&
              strncmp(resp, "OK", 2) == 0)
                 ? 0
                 : -1;
    close_fast(fd);
    return rc;
}

// naming-server lookup only (no storage server involved)
static int do_lookup(struct targ *t, const char *path)
{
    if (t->nm < 0 && (t->nm = nm_connect()) < 0)
        return -1;
    char resp[MAX_MSG + 1];
    if (send_fmt(t->nm, "get_info %s", path) < 0 || recv_msg(t->nm, resp, sizeof(resp)) < 0)
    {
        close(t->nm);
        t->nm = -1;
        return -1;
    }
    return strncmp(resp, "SS ", 3) == 0 ? 0 : -1;
}

// one metadata request: create or delete (seq: sent to the baseline server)
static int meta_req(struct targ *t, const char *req)
{
    char resp[MAX_MSG + 1];
    int fd = mode_nfs ? t->nm : tcp_connect(host, port);
    if (fd < 0)
        return -1;
    int rc = (send_msg(fd, req) == 0 && recv_msg(fd, resp, sizeof(resp)) >= 0 && strncmp(resp, "OK", 2) == 0) ? 0 : -1;
    if (!mode_nfs)
        close_fast(fd);
    return rc;
}

static void record(struct targ *t, double us)
{
    if (t->nlat == t->caplat)
    {
        t->caplat = t->caplat ? t->caplat * 2 : 65536;
        t->lat = realloc(t->lat, (size_t)t->caplat * sizeof(double));
    }
    t->lat[t->nlat++] = us;
}

static void *worker(void *arg)
{
    struct targ *t = arg;
    t->nm = mode_nfs ? nm_connect() : -1;
    while (!stop_flag)
    {
        const char *path = paths[pick(t)];
        int rec = recording;
        if (op == OP_META)
        {
            char dir[MAX_PATH_LEN], req[MAX_MSG];
            parent_path(path, dir, sizeof(dir));
            if (mode_nfs && t->nm < 0 && (t->nm = nm_connect()) < 0)
                continue;
            long n = t->meta_seq++;
            const char *verbs[2] = {"create", "delete"};
            for (int k = 0; k < 2; k++)
            {
                snprintf(req, sizeof(req), "%s %s/m_%d_%ld.txt", verbs[k], dir, t->id, n);
                double t0 = now_sec();
                int rc = meta_req(t, req);
                double us = (now_sec() - t0) * 1e6;
                if (rec)
                {
                    if (rc == 0)
                    {
                        t->ops++;
                        record(t, us);
                    }
                    else
                        t->errors++;
                }
            }
            continue;
        }
        int this_op = op;
        if (op == OP_MIX)
            this_op = (int)(xorshift(&t->rng) % 100) < read_pct ? OP_READ : OP_WRITE;
        double t0 = now_sec();
        int rc;
        switch (this_op)
        {
        case OP_READ:
            rc = do_read(t, path);
            break;
        case OP_WRITE:
            rc = do_write(t, path);
            break;
        case OP_INFO:
            rc = do_info(t, path);
            break;
        default:
            rc = do_lookup(t, path);
            break;
        }
        double us = (now_sec() - t0) * 1e6;
        if (!rec)
            continue;
        if (rc == 0)
        {
            t->ops++;
            record(t, us);
        }
        else if (rc == -2)
        {
            t->ops++;
            t->vfail++;
            record(t, us);
        }
        else
            t->errors++;
    }
    if (t->nm >= 0)
        close(t->nm);
    return NULL;
}

static int cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void load_paths(const char *file, int hot)
{
    FILE *f = fopen(file, "r");
    if (!f)
    {
        perror(file);
        exit(1);
    }
    char line[MAX_PATH_LEN];
    int cap = 0;
    while (fgets(line, sizeof(line), f))
    {
        strip_newline(line);
        if (!line[0])
            continue;
        if (npaths == cap)
        {
            cap = cap ? cap * 2 : 1024;
            paths = realloc(paths, (size_t)cap * sizeof(char *));
        }
        paths[npaths++] = strdup(line);
    }
    fclose(f);
    if (hot > 0 && hot < npaths)
        npaths = hot;
    if (npaths == 0)
    {
        fprintf(stderr, "no paths\n");
        exit(1);
    }
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    const char *pfile = NULL;
    int hot = 0;
    for (int i = 1; i < argc; i++)
    {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(a, "--mode"))
            mode_nfs = strcmp(v, "nfs") == 0, i++;
        else if (!strcmp(a, "--host"))
            snprintf(host, sizeof(host), "%s", v), i++;
        else if (!strcmp(a, "--port"))
            port = atoi(v), i++;
        else if (!strcmp(a, "--threads"))
            nthreads = atoi(v), i++;
        else if (!strcmp(a, "--duration"))
            duration = atof(v), i++;
        else if (!strcmp(a, "--warmup"))
            warmup = atof(v), i++;
        else if (!strcmp(a, "--size"))
            fsize = (size_t)atoll(v), i++;
        else if (!strcmp(a, "--paths"))
            pfile = v, i++;
        else if (!strcmp(a, "--read-pct"))
            read_pct = atoi(v), i++;
        else if (!strcmp(a, "--zipf"))
            zipf_s = atof(v), i++;
        else if (!strcmp(a, "--hot"))
            hot = atoi(v), i++;
        else if (!strcmp(a, "--label"))
            snprintf(label, sizeof(label), "%s", v), i++;
        else if (!strcmp(a, "--verify"))
            verify = 1;
        else if (!strcmp(a, "--init"))
            do_init = 1;
        else if (!strcmp(a, "--op"))
        {
            op = !strcmp(v, "read") ? OP_READ : !strcmp(v, "write") ? OP_WRITE : !strcmp(v, "mix") ? OP_MIX
                                            : !strcmp(v, "info")    ? OP_INFO
                                            : !strcmp(v, "lookup")  ? OP_LOOKUP
                                                                    : OP_META;
            i++;
        }
        else
        {
            fprintf(stderr, "unknown option %s\n", a);
            return 1;
        }
    }
    if (!pfile)
    {
        fprintf(stderr, "--paths is required\n");
        return 1;
    }
    load_paths(pfile, hot);

    if (do_init)
    {
        struct targ t = {0};
        t.rng = 88172645463325252ULL;
        t.nm = mode_nfs ? nm_connect() : -1;
        t.buf = malloc(fsize);
        verify = 1;
        int bad = 0;
        for (int i = 0; i < npaths; i++)
            if (do_write(&t, paths[i]) != 0)
                bad++;
        printf("init: wrote %d files of %zu bytes, %d failed\n", npaths - bad, fsize, bad);
        return bad != 0;
    }

    if (zipf_s > 0)
    {
        zipf_cdf = malloc((size_t)npaths * sizeof(double));
        double sum = 0;
        for (int i = 0; i < npaths; i++)
            sum += 1.0 / pow(i + 1, zipf_s);
        double acc = 0;
        for (int i = 0; i < npaths; i++)
        {
            acc += 1.0 / pow(i + 1, zipf_s) / sum;
            zipf_cdf[i] = acc;
        }
    }

    struct targ *ts = calloc((size_t)nthreads, sizeof(struct targ));
    pthread_t *th = calloc((size_t)nthreads, sizeof(pthread_t));
    for (int i = 0; i < nthreads; i++)
    {
        ts[i].id = i;
        ts[i].rng = 0x9E3779B97F4A7C15ULL * (uint64_t)(i + 1) + (uint64_t)getpid();
        ts[i].buf = malloc(fsize > 16 ? fsize : 16);
        memset(ts[i].buf, 'a', fsize);
        pthread_create(&th[i], NULL, worker, &ts[i]);
    }
    usleep((useconds_t)(warmup * 1e6));
    double t0 = now_sec();
    recording = 1;
    usleep((useconds_t)(duration * 1e6));
    recording = 0;
    double secs = now_sec() - t0;
    stop_flag = 1;
    for (int i = 0; i < nthreads; i++)
        pthread_join(th[i], NULL);

    long ops = 0, errors = 0, vfail = 0, n = 0;
    uint64_t bytes = 0;
    for (int i = 0; i < nthreads; i++)
    {
        ops += ts[i].ops;
        errors += ts[i].errors;
        vfail += ts[i].vfail;
        bytes += ts[i].bytes;
        n += ts[i].nlat;
    }
    double *all = malloc((size_t)(n ? n : 1) * sizeof(double));
    long k = 0;
    for (int i = 0; i < nthreads; i++)
    {
        memcpy(all + k, ts[i].lat, (size_t)ts[i].nlat * sizeof(double));
        k += ts[i].nlat;
    }
    qsort(all, (size_t)n, sizeof(double), cmp_d);
#define PCT(p) (n ? all[(long)((p) * (n - 1))] : 0.0)
    const char *opn[] = {"read", "write", "mix", "info", "lookup", "meta"};
    printf("%s,%s,%s,%d,%zu,%ld,%.2f,%.0f,%.1f,%.0f,%.0f,%.0f,%.0f,%ld,%ld\n", label, mode_nfs ? "nfs" : "seq",
           opn[op], nthreads, fsize, ops, secs, ops / secs, bytes / secs / 1048576.0, PCT(0.50), PCT(0.95), PCT(0.99),
           n ? all[n - 1] : 0.0, errors, vfail);
    return 0;
}
