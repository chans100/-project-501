/*
 * Peer program.
 *
 * Talks to the tracker with LIST, GET, createtracker, and updatetracker.
 * Listens for other peers and serves shared files 1024 bytes at a time.
 */

#include "netutil.h"

#define REPLY_CAP (256 * 1024)
#define MAX_CHUNK 1024

static char tracker_ip[64] = "127.0.0.1";
static int tracker_port = 3490;
static int update_interval = 900;
static int my_port = 5001;
static char my_ip[64] = "127.0.0.1";
static char shared_dir[256] = "shared";
static int send_delay_ms = 0;   /* wait before sending each chunk, from serverThreadConfig.cfg */
static int demo_quiet = 0;      /* PEER_DEMO=1: print only the lines the demo asks for */
static mutex_t print_lock;
static mutex_t send_delay_lock;

static int load_key_file(const char *path, char lines[][256], int max_lines) {
    FILE *f = fopen(path, "r");
    char buf[256];
    int n = 0;
    if (!f) {
        return -1;
    }
    while (n < max_lines && fgets(buf, sizeof buf, f)) {
        trim_inplace(buf);
        if (buf[0] == '\0' || buf[0] == '#') {
            continue;
        }
        snprintf(lines[n], 256, "%s", buf);
        n++;
    }
    fclose(f);
    return n;
}

static int load_config_from(const char *dir) {
    char path[512];
    char lines[4][256];
    int n;

    if (path_join(path, sizeof path, dir, "clientThreadConfig.cfg") != 0) {
        return -1;
    }
    n = load_key_file(path, lines, 4);
    if (n < 2) {
        return -1;
    }
    tracker_port = atoi(lines[0]);
    snprintf(tracker_ip, sizeof tracker_ip, "%s", lines[1]);
    if (n >= 3) {
        update_interval = atoi(lines[2]);
    }

    if (path_join(path, sizeof path, dir, "serverThreadConfig.cfg") != 0) {
        return -1;
    }
    n = load_key_file(path, lines, 4);
    if (n < 2) {
        return -1;
    }
    /* first line is the port, last line is the shared folder.
       if there is a line in between, it is the send delay in ms */
    my_port = atoi(lines[0]);
    snprintf(shared_dir, sizeof shared_dir, "%s", lines[n - 1]);
    if (n >= 3) {
        send_delay_ms = atoi(lines[1]);
    }
    if (tracker_port < 1 || tracker_port > 65535 || my_port < 1 || my_port > 65535) {
        logmsg("A config file has an invalid port.\n");
        return -1;
    }
    if (update_interval < 1) {
        update_interval = 900;
    }
    if (send_delay_ms < 0) {
        send_delay_ms = 0;
    }
    return 0;
}

static int exe_dir(const char *argv0, char *out, size_t cap) {
    char *slash;
    char *other;
    if (!argv0 || !argv0[0]) {
        return 0;
    }
    snprintf(out, cap, "%s", argv0);
    slash = strrchr(out, '\\');
    other = strrchr(out, '/');
    if (other && (!slash || other > slash)) {
        slash = other;
    }
    if (!slash) {
        return 0;
    }
    *slash = '\0';
    return out[0] != '\0';
}

static int load_config(const char *argv0) {
    char dir[512];
    if (load_config_from(".") == 0) {
        return 0;
    }
    if (exe_dir(argv0, dir, sizeof dir) && load_config_from(dir) == 0) {
        if (change_dir(dir) != 0) {
            logmsg("Cannot enter %s\n", dir);
            return -1;
        }
        return 0;
    }
    logmsg("Missing clientThreadConfig.cfg or serverThreadConfig.cfg.\n");
    logmsg("Run this program from the peer1, peer2, or peer3 folder.\n");
    return -1;
}

static int tracker_exchange(const char *msg, char *reply, int cap, int show) {
    socket_t s;
    int n = 0;
    if (cap <= 0) {
        return -1;
    }
    reply[0] = '\0';
    s = connect_to(tracker_ip, tracker_port);
    if (s == SOCK_INVALID) {
        logmsg("Cannot connect to tracker %s:%d\n", tracker_ip, tracker_port);
        return -1;
    }
    if (show) {
        logmsg(">> %s", msg);
    }
    if (send_all(s, msg, (int)strlen(msg)) < 0) {
        close_socket(s);
        return -1;
    }
    while (n < cap - 1) {
        int r = recv(s, reply + n, cap - 1 - n, 0);
        if (r <= 0) {
            break;
        }
        n += r;
    }
    reply[n] = '\0';
    close_socket(s);
    if (show) {
        logmsg("<< %s%s", reply, (n > 0 && reply[n - 1] == '\n') ? "" : "\n");
    }
    return n;
}

static void remember_refresh(const char *filename, int start, int end);
static void refresh_shared_files(void);

static void do_list(void) {
    char reply[REPLY_CAP];
    if (demo_quiet) {
        logmsg("LIST\n");
    }
    tracker_exchange("<REQ LIST>\n", reply, (int)sizeof reply, demo_quiet ? 0 : 1);
}

static void createtracker(char *filename, int filesize, char *description, char *md5) {
    char msg[2048];
    char reply[8192];

    snprintf(msg, sizeof msg,
             "<createtracker %s %d %s %s %s %d>\n",
             filename, filesize, description, md5, my_ip, my_port);
    if (demo_quiet) {
        logmsg("createtracker %s %d %s %s\n", filename, filesize, description, md5);
    }
    tracker_exchange(msg, reply, (int)sizeof reply, demo_quiet ? 0 : 1);
    if (demo_quiet && strstr(reply, "succ") == NULL) {
        logmsg("createtracker %s failed\n", filename);
    }
    if (strstr(reply, "succ") != NULL) {
        remember_refresh(filename, 0, filesize);
    }
}

#define MAX_REFRESH 64

typedef struct {
    char filename[256];
    int start;
    int end;
} refresh_entry;

static refresh_entry refreshes[MAX_REFRESH];
static int nrefresh = 0;
static mutex_t refresh_lock;

static void remember_refresh(const char *filename, int start, int end) {
    int i;
    mutex_lock(&refresh_lock);
    for (i = 0; i < nrefresh; i++) {
        if (strcmp(refreshes[i].filename, filename) == 0) {
            refreshes[i].start = start;
            refreshes[i].end = end;
            mutex_unlock(&refresh_lock);
            return;
        }
    }
    if (nrefresh < MAX_REFRESH) {
        snprintf(refreshes[nrefresh].filename, sizeof refreshes[nrefresh].filename, "%s", filename);
        refreshes[nrefresh].start = start;
        refreshes[nrefresh].end = end;
        nrefresh++;
    }
    mutex_unlock(&refresh_lock);
}

static void updatetracker_ex(char *filename, int start, int end, int show) {
    char msg[2048];
    char reply[8192];

    snprintf(msg, sizeof msg,
             "<updatetracker %s %d %d %s %d>\n",
             filename, start, end, my_ip, my_port);
    tracker_exchange(msg, reply, (int)sizeof reply, show);
    if (strstr(reply, "succ") != NULL) {
        remember_refresh(filename, start, end);
    }
}

static void updatetracker(char *filename, int start, int end) {
    updatetracker_ex(filename, start, end, 1);
}

/* Re-send the last successful range for each file every update_interval seconds. */
THREAD_FN(refresh_thread, arg) {
    (void)arg;
    if (!demo_quiet) {
        logmsg("updatetracker refresh every %d seconds\n", update_interval);
    }
    for (;;) {
        refresh_entry copy[MAX_REFRESH];
        int n;
        int i;
        sleep_ms(update_interval * 1000);
        mutex_lock(&refresh_lock);
        n = nrefresh;
        if (n > 0) {
            memcpy(copy, refreshes, (size_t)n * sizeof copy[0]);
        }
        mutex_unlock(&refresh_lock);
        refresh_shared_files();
        for (i = 0; i < n; i++) {
            if (!demo_quiet) {
                logmsg("Periodic updatetracker %s %d-%d\n", copy[i].filename, copy[i].start, copy[i].end);
            }
            updatetracker(copy[i].filename, copy[i].start, copy[i].end);
        }
    }
    THREAD_RETURN;
}

static int safe_name(const char *name) {
    if (!name || !name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return 0;
    }
    return strchr(name, '/') == NULL && strchr(name, '\\') == NULL;
}

/* a file is still downloading if its tracker file is still in the cache folder */
static int still_downloading(const char *name) {
    char path[512];
    snprintf(path, sizeof path, "cache/%s.track", name);
    return file_size_of(path) >= 0;
}

static void refresh_shared_files(void) {
#ifdef _WIN32
    char pattern[512];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pattern, sizeof pattern, "%s\\*", shared_dir);
    h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        char path[512];
        long long sz;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
        }
        if (!safe_name(fd.cFileName) || still_downloading(fd.cFileName)) {
            continue;
        }
        if (path_join(path, sizeof path, shared_dir, fd.cFileName) != 0) {
            continue;
        }
        sz = file_size_of(path);
        if (sz <= 0) {
            continue;
        }
        updatetracker((char *)fd.cFileName, 0, (int)sz);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *dir = opendir(shared_dir);
    struct dirent *ent;
    if (!dir) {
        return;
    }
    while ((ent = readdir(dir)) != NULL) {
        char path[512];
        long long sz;
        if (!safe_name(ent->d_name) || still_downloading(ent->d_name)) {
            continue;
        }
        if (path_join(path, sizeof path, shared_dir, ent->d_name) != 0) {
            continue;
        }
        sz = file_size_of(path);
        if (sz <= 0) {
            continue;
        }
        updatetracker(ent->d_name, 0, (int)sz);
    }
    closedir(dir);
#endif
}

/* True if every chunk covering [start, start+size) is marked done in the
 * resume record. Complete seeds have no .rec/.track and may serve anything. */
static int can_serve_range(const char *name, long start, int size) {
    char rec_path[512];
    char track_path[512];
    FILE *r;
    long first;
    long last;
    long i;
    long rec_len;

    snprintf(track_path, sizeof track_path, "cache/%s.track", name);
    snprintf(rec_path, sizeof rec_path, "cache/%s.rec", name);
    rec_len = file_size_of(rec_path);
    if (rec_len < 0 && file_size_of(track_path) < 0) {
        return 1; /* finished seed */
    }
    if (rec_len <= 0 || start < 0 || size <= 0) {
        return 0;
    }
    first = start / MAX_CHUNK;
    last = (start + size - 1) / MAX_CHUNK;
    if (last >= rec_len) {
        return 0;
    }
    r = fopen(rec_path, "rb");
    if (!r) {
        return 0;
    }
    for (i = first; i <= last; i++) {
        if (fseek(r, i, SEEK_SET) != 0 || fgetc(r) != '1') {
            fclose(r);
            return 0;
        }
    }
    fclose(r);
    return 1;
}

THREAD_FN(serve_peer, arg) {
    socket_t s = (socket_t)(intptr_t)arg;
    char line[1024];
    char reply[64 + MAX_CHUNK];

    while (recv_line(s, line, sizeof line) >= 0) {
        char cmd[16];
        char name[256];
        long start;
        int size;
        char path[512];
        FILE *f;
        int got;
        int hlen;

        unwrap_msg(line);
        if (sscanf(line, "%15s %255s %ld %d", cmd, name, &start, &size) != 4 ||
            !str_ieq(cmd, "GET") || !safe_name(name) || start < 0) {
            send_all(s, "<GET invalid>\n", 14);
            continue;
        }
        if (size <= 0 || size > MAX_CHUNK) {
            logmsg("Rejected request for %d bytes of %s (max is %d)\n", size, name, MAX_CHUNK);
            send_all(s, "<GET invalid>\n", 14);
            continue;
        }
        /* Do not serve holes in a file that is still being assembled. */
        if (!can_serve_range(name, start, size)) {
            send_all(s, "<GET invalid>\n", 14);
            continue;
        }
        if (path_join(path, sizeof path, shared_dir, name) != 0 || !(f = fopen(path, "rb"))) {
            send_all(s, "<GET invalid>\n", 14);
            continue;
        }

        /* Each connection waits on its own. A shared wait made the seed send
           one chunk at a time, so part of the large file never left before
           this peer quit and the download timed out. */
        if (send_delay_ms > 0) {
            sleep_ms(send_delay_ms);
        }

        got = 0;
        if (fseek(f, start, SEEK_SET) == 0) {
            got = (int)fread(reply + 64, 1, (size_t)size, f);
        }
        fclose(f);
        hlen = snprintf(reply, 64, "<REP CHUNK %d>\n", got);
        memmove(reply + hlen, reply + 64, (size_t)got);
        if (send_all(s, reply, hlen + got) < 0) {
            break;
        }
    }
    close_socket(s);
    THREAD_RETURN;
}

THREAD_FN(listen_thread, arg) {
    socket_t ls = listen_on(my_port);
    (void)arg;
    if (ls == SOCK_INVALID) {
        logmsg("Cannot listen on port %d, is another peer using it?\n", my_port);
        THREAD_RETURN;
    }
    if (!demo_quiet) {
        logmsg("Listening for other peers on port %d\n", my_port);
    }

    for (;;) {
        struct sockaddr_in from;
        socklen_t len = sizeof from;
        thread_t t;
        socket_t c = accept(ls, (struct sockaddr *)&from, &len);
        if (c == SOCK_INVALID) {
            continue;
        }
        if (!demo_quiet) {
            logmsg("Peer %s connected\n", inet_ntoa(from.sin_addr));
        }
        if (!thread_start(&t, serve_peer, (void *)(intptr_t)c)) {
            logmsg("Could not start a thread for that peer\n");
            close_socket(c);
            continue;
        }
        thread_detach(t);
    }
    THREAD_RETURN;
}

static void do_download(const char *name, const char *ip, int port) {
    socket_t s;
    char path[512];
    char line[256];
    char buf[MAX_CHUNK];
    FILE *out;
    long start = 0;
    int ok = 0;

    if (!safe_name(name) || port < 1 || port > 65535) {
        logmsg("Usage: download <filename> <ip> <port>\n");
        return;
    }
    if (path_join(path, sizeof path, shared_dir, name) != 0) {
        return;
    }
    s = connect_to(ip, port);
    if (s == SOCK_INVALID) {
        logmsg("Cannot connect to peer %s:%d\n", ip, port);
        return;
    }
    out = fopen(path, "wb");
    if (!out) {
        logmsg("Cannot create %s\n", path);
        close_socket(s);
        return;
    }

    logmsg("File %s requested from %s %d\n", name, ip, port);
    for (;;) {
        char req[512];
        int n;
        snprintf(req, sizeof req, "<GET %s %ld %d>\n", name, start, MAX_CHUNK);
        if (send_all(s, req, (int)strlen(req)) < 0 || recv_line(s, line, sizeof line) < 0) {
            logmsg("Lost connection to %s %d\n", ip, port);
            break;
        }
        if (sscanf(line, "<REP CHUNK %d>", &n) != 1 || n < 0 || n > MAX_CHUNK) {
            logmsg("Peer said: %s (does it have %s?)\n", line, name);
            break;
        }
        if (n == 0) {
            ok = 1;
            break;
        }
        if (recv_all(s, buf, n) < 0 || fwrite(buf, 1, (size_t)n, out) != (size_t)n) {
            logmsg("Error while receiving %s\n", name);
            break;
        }
        logmsg("Downloading %ld to %ld bytes of %s from %s %d\n", start, start + n - 1, name, ip, port);
        start += n;
        if (n < MAX_CHUNK) {
            ok = 1;
            break;
        }
    }
    fclose(out);
    close_socket(s);

    if (ok) {
        logmsg("File %s download complete (%ld bytes)\n", name, start);
        updatetracker((char *)name, 0, (int)start);
    } else {
        remove(path);
        logmsg("Download of %s failed\n", name);
    }
}

static int extract_get_body(const char *text, char **out_body, size_t *out_len,
                            char *out_md5, size_t md5_cap) {
    const char *b;
    const char *e;
    const char *body;
    const char *md5_at;
    size_t blen;
    *out_body = NULL;
    *out_len = 0;
    if (out_md5 && md5_cap) {
        out_md5[0] = '\0';
    }
    b = strstr(text, "REP GET BEGIN");
    if (!b) {
        return -1;
    }
    body = strchr(b, '\n');
    if (!body) {
        return -1;
    }
    body++;
    e = strstr(body, "<$REP GET END");
    if (!e) {
        e = strstr(body, "<REP GET END");
    }
    if (!e) {
        return -1;
    }
    blen = (size_t)(e - body);
    {
        char *copy = (char *)malloc(blen + 1);
        if (!copy) {
            return -1;
        }
        memcpy(copy, body, blen);
        copy[blen] = '\0';
        *out_body = copy;
        *out_len = blen;
    }
    md5_at = strstr(e, "END");
    if (out_md5 && md5_cap && md5_at) {
        md5_at += 3;
        while (*md5_at && isspace((unsigned char)*md5_at)) {
            md5_at++;
        }
        sscanf(md5_at, "%32s", out_md5);
        {
            size_t n = strlen(out_md5);
            if (n > 0 && out_md5[n - 1] == '>') {
                out_md5[n - 1] = '\0';
            }
        }
    }
    return 0;
}

typedef struct {
    char ip[64];
    int port;
    long start;
    long end;
    long long ts;
} seed_t;

static int parse_seeds(const char *body, char *filename, size_t fncap, long *filesize,
                       seed_t *seeds, int cap) {
    const char *p = body;
    int n = 0;
    filename[0] = '\0';
    *filesize = 0;
    while (*p) {
        char line[1024];
        size_t i = 0;
        while (*p && *p != '\n' && i + 1 < sizeof line) {
            if (*p != '\r') {
                line[i++] = *p;
            }
            p++;
        }
        if (*p == '\n') {
            p++;
        }
        line[i] = '\0';
        trim_inplace(line);
        if (line[0] == '\0' || line[0] == '#') {
            continue;
        }
        if (strncmp(line, "Filename:", 9) == 0) {
            snprintf(filename, fncap, "%s", line + 9);
            trim_inplace(filename);
        } else if (strncmp(line, "Filesize:", 9) == 0 || strncmp(line, "Fizesize:", 9) == 0) {
            *filesize = atol(line + 9);
        } else if (n < cap) {
            seed_t s;
            memset(&s, 0, sizeof s);
            if (sscanf(line, "%63[^:]:%d:%ld:%ld:%lld",
                       s.ip, &s.port, &s.start, &s.end, &s.ts) == 5) {
                seeds[n++] = s;
            }
        }
    }
    return n;
}

#define START_SPREAD 6      /* peers start downloading at different sixths of the file */
#define MAX_TRIES 40        /* how many times to ask the tracker again before giving up */
#define MAX_DOWNLOAD_WORKERS 4

/* one open connection to the peer we are downloading from.
   it gets reused for every chunk instead of reconnecting each time */
typedef struct {
    socket_t s;
    char ip[64];
    int port;
} peer_conn;

static void conn_close(peer_conn *c) {
    if (c->s != SOCK_INVALID) {
        close_socket(c->s);
        c->s = SOCK_INVALID;
    }
}

/* asks ip:port for size bytes of name starting at offset.
   returns how many bytes we got.
   -2 means this peer is unreachable, -1 means it answered but did not have the chunk. */
static int pull_chunk(peer_conn *c, const char *ip, int port, const char *name,
                      long offset, int size, char *buf) {
    char req[512];
    char line[256];
    int n = 0;

    if (c->s == SOCK_INVALID || c->port != port || strcmp(c->ip, ip) != 0) {
        conn_close(c);
        c->s = connect_to(ip, port);
        if (c->s == SOCK_INVALID) {
            return -2;
        }
        snprintf(c->ip, sizeof c->ip, "%s", ip);
        c->port = port;
    }
    snprintf(req, sizeof req, "<GET %s %ld %d>\n", name, offset, size);
    if (send_all(c->s, req, (int)strlen(req)) < 0 || recv_line(c->s, line, sizeof line) < 0) {
        conn_close(c);
        return -2;
    }
    if (sscanf(line, "<REP CHUNK %d>", &n) != 1 || n <= 0 || n > size) {
        conn_close(c);
        return -1;
    }
    if (recv_all(c->s, buf, n) < 0) {
        conn_close(c);
        return -2;
    }
    return n;
}

/* sends GET name.track to the tracker, checks the MD5 and saves it in the cache.
   returns the tracker file text (caller frees it), or NULL if it failed */
static char *get_tracker_file(const char *name, char *cache_path, size_t cap, int show) {
    char msg[512];
    char *reply;
    char *body = NULL;
    size_t body_len = 0;
    char claimed[40] = "";
    char actual[33];
    int n;

    reply = (char *)malloc(REPLY_CAP);
    if (!reply) {
        return NULL;
    }
    snprintf(msg, sizeof msg, "<GET %s>\n", name);
    n = tracker_exchange(msg, reply, REPLY_CAP, show);
    if (n < 0) {
        free(reply);
        return NULL;
    }
    if (strstr(reply, "ferr") != NULL && strstr(reply, "REP GET BEGIN") == NULL) {
        logmsg("GET failed for %s\n", name);
        free(reply);
        return NULL;
    }
    if (extract_get_body(reply, &body, &body_len, claimed, sizeof claimed) != 0) {
        logmsg("Malformed GET reply for %s\n", name);
        free(reply);
        return NULL;
    }
    free(reply);

    md5_buffer(body, body_len, actual);
    if (claimed[0] && strcmp(claimed, actual) != 0) {
        logmsg("GET MD5 mismatch for %s (got %s, expected %s)\n", name, actual, claimed);
        free(body);
        return NULL;
    }

    ensure_dir("cache");
    if (path_join(cache_path, cap, "cache", name) != 0 ||
        write_file_all(cache_path, body, body_len) != 0) {
        logmsg("Cannot save tracker file to cache\n");
        free(body);
        return NULL;
    }
    if (show) {
        logmsg("Saved tracker file to %s (MD5 ok)\n", cache_path);
    }
    return body;
}

/* reads the "MD5:" line of a tracker file */
static void parse_md5(const char *body, char *out) {
    const char *p = strstr(body, "MD5:");
    out[0] = '\0';
    if (p) {
        sscanf(p + 4, "%32s", out);
    }
}

typedef struct {
    char track_name[256];
    char filename[256];
    char path[512];
    long filesize;
    long total;
    long first;
    long done;
    long next_pick;
    int nseeds;
    int seed_generation;
    int stop;
    int failed;
    seed_t seeds[128];
    unsigned char *have;
    unsigned char *claimed;
    FILE *out;
    FILE *rec;
    mutex_t lock;             /* protects chunk state and shared file writes */
    mutex_t refresh_lock;     /* prevents simultaneous tracker GETs for this file */
    mutex_t announce_lock;    /* keeps tracker range updates in increasing order */
    char worker_ip[MAX_DOWNLOAD_WORKERS][64];
    int worker_port[MAX_DOWNLOAD_WORKERS];
    char down_ip[32][64];
    int down_port[32];
    int ndown;
} download_job;

typedef struct {
    download_job *job;
    int id;
} download_worker_arg;

static int peer_marked_down(download_job *job, const char *ip, int port) {
    int i;
    for (i = 0; i < job->ndown; i++) {
        if (job->down_port[i] == port && strcmp(job->down_ip[i], ip) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Peers 1 and 2 stay listed for 15 minutes after they quit.
   Skip a peer that stopped answering so the others can finish. */
static void mark_seed_down(download_job *job, const char *ip, int port) {
    mutex_lock(&job->lock);
    if (job->ndown < 32 && !peer_marked_down(job, ip, port)) {
        snprintf(job->down_ip[job->ndown], 64, "%s", ip);
        job->down_port[job->ndown] = port;
        job->ndown++;
    }
    mutex_unlock(&job->lock);
}

static int worker_choose_seed(download_job *job, int worker_id, long off, int want,
                              const int *tried, peer_conn *conn, seed_t *chosen,
                              int *chosen_index, int *generation) {
    int i;
    int best = -1;
    int best_current = 0;
    int best_unreserved = 0;

    mutex_lock(&job->lock);
    *generation = job->seed_generation;
    for (i = 0; i < job->nseeds; i++) {
        seed_t *sd = &job->seeds[i];
        int current;
        int unreserved = 1;
        int j;

        /* end is exclusive in tracker entries (0:filesize covers the whole file) */
        if (tried[i] || peer_marked_down(job, sd->ip, sd->port) ||
            sd->start > off || sd->end < off + want ||
            (sd->port == my_port && strcmp(sd->ip, my_ip) == 0)) {
            continue;
        }
        current = conn->s != SOCK_INVALID && sd->port == conn->port &&
                  strcmp(sd->ip, conn->ip) == 0;
        for (j = 0; j < MAX_DOWNLOAD_WORKERS; j++) {
            if (j != worker_id && job->worker_port[j] == sd->port &&
                job->worker_port[j] != 0 && strcmp(job->worker_ip[j], sd->ip) == 0) {
                unreserved = 0;
                break;
            }
        }
        /* Prefer full-file seeds, then an already-open peer, then newest timestamp. */
        {
            int full = (sd->start == 0 && sd->end >= job->filesize);
            int best_full = (best >= 0 && job->seeds[best].start == 0 &&
                             job->seeds[best].end >= job->filesize);
            if (best < 0 || (full && !best_full) ||
                (full == best_full && current && !best_current) ||
                (full == best_full && current == best_current && unreserved && !best_unreserved) ||
                (full == best_full && current == best_current &&
                 unreserved == best_unreserved && sd->ts > job->seeds[best].ts)) {
                best = i;
                best_current = current;
                best_unreserved = unreserved;
            }
        }
    }
    if (best >= 0) {
        *chosen = job->seeds[best];
        *chosen_index = best;
        snprintf(job->worker_ip[worker_id], sizeof job->worker_ip[worker_id], "%s", chosen->ip);
        job->worker_port[worker_id] = chosen->port;
    }
    mutex_unlock(&job->lock);
    return best >= 0;
}

static void worker_release_seed(download_job *job, int worker_id, const seed_t *seed) {
    mutex_lock(&job->lock);
    if (job->worker_port[worker_id] == seed->port &&
        strcmp(job->worker_ip[worker_id], seed->ip) == 0) {
        job->worker_ip[worker_id][0] = '\0';
        job->worker_port[worker_id] = 0;
    }
    mutex_unlock(&job->lock);
}

static int worker_refresh_seeds(download_job *job, int observed_generation) {
    char cache_path[512];
    char parsed_name[256];
    char *body;
    long parsed_size = 0;
    seed_t refreshed[128];
    int count;

    mutex_lock(&job->refresh_lock);
    mutex_lock(&job->lock);
    if (job->seed_generation != observed_generation) {
        mutex_unlock(&job->lock);
        mutex_unlock(&job->refresh_lock);
        return 1; /* another worker already refreshed the list */
    }
    mutex_unlock(&job->lock);

    body = get_tracker_file(job->track_name, cache_path, sizeof cache_path, 0);
    if (!body) {
        mutex_unlock(&job->refresh_lock);
        return 0;
    }
    count = parse_seeds(body, parsed_name, sizeof parsed_name, &parsed_size, refreshed, 128);
    free(body);
    if (strcmp(parsed_name, job->filename) != 0 || parsed_size != job->filesize) {
        mutex_unlock(&job->refresh_lock);
        return 0;
    }
    mutex_lock(&job->lock);
    memcpy(job->seeds, refreshed, (size_t)count * sizeof refreshed[0]);
    job->nseeds = count;
    job->seed_generation++;
    mutex_unlock(&job->lock);
    mutex_unlock(&job->refresh_lock);
    return 1;
}

static void announce_download_range(download_job *job) {
    long best_start = -1;
    long best_count = 0;
    long run_start = -1;
    long run_count = 0;
    long i;
    int start_byte;
    int end_byte;

    mutex_lock(&job->announce_lock);
    mutex_lock(&job->lock);
    for (i = 0; i <= job->total; i++) {
        if (i < job->total && job->have[i]) {
            if (run_start < 0) {
                run_start = i;
            }
            run_count++;
        } else {
            if (run_count > best_count) {
                best_start = run_start;
                best_count = run_count;
            }
            run_start = -1;
            run_count = 0;
        }
    }
    mutex_unlock(&job->lock);
    if (best_start >= 0 && best_count > 0) {
        long end = (best_start + best_count) * MAX_CHUNK;
        if (end > job->filesize) {
            end = job->filesize;
        }
        start_byte = (int)(best_start * MAX_CHUNK);
        end_byte = (int)end;
        updatetracker_ex(job->filename, start_byte, end_byte, 0);
    }
    mutex_unlock(&job->announce_lock);
}

static void download_worker_run(download_worker_arg *arg) {
    download_job *job = arg->job;
    int id = arg->id;
    peer_conn conn;
    char chunk[MAX_CHUNK];

    conn.s = SOCK_INVALID;
    conn.ip[0] = '\0';
    conn.port = 0;
    for (;;) {
        long k = -1;
        long off;
        int want;
        long scanned;
        int got = -1;
        int tries = 0;

        mutex_lock(&job->lock);
        if (job->stop || job->done >= job->total) {
            mutex_unlock(&job->lock);
            break;
        }
        for (scanned = 0; scanned < job->total; scanned++) {
            long candidate = (job->next_pick + scanned) % job->total;
            if (!job->have[candidate] && !job->claimed[candidate]) {
                k = candidate;
                job->claimed[k] = 1;
                job->next_pick = (k + 1) % job->total;
                break;
            }
        }
        mutex_unlock(&job->lock);
        if (k < 0) {
            sleep_ms(25); /* other workers currently own all remaining chunks */
            continue;
        }

        off = k * MAX_CHUNK;
        want = (job->filesize - off > MAX_CHUNK) ? MAX_CHUNK : (int)(job->filesize - off);
        {
        char from_ip[64];
        int from_port = 0;
        from_ip[0] = '\0';
        while (tries < MAX_TRIES && got != want) {
            int tried[128] = {0};
            int generation = 0;
            int best;
            seed_t seed;

            while (worker_choose_seed(job, id, off, want, tried, &conn, &seed, &best,
                                      &generation)) {
                /* One chunk at a time for this peer, so 1024 chunks at 80 ms
                   still takes at least 1 minute 20 seconds. */
                mutex_lock(&send_delay_lock);
                got = pull_chunk(&conn, seed.ip, seed.port, job->filename, off, want,
                                 chunk);
                mutex_unlock(&send_delay_lock);
                if (got == want) {
                    snprintf(from_ip, sizeof from_ip, "%s", seed.ip);
                    from_port = seed.port;
                    break;
                }
                if (got == -2) {
                    mark_seed_down(job, seed.ip, seed.port);
                }
                tried[best] = 1;
                worker_release_seed(job, id, &seed);
                got = -1;
            }
            if (got == want) {
                break;
            }
            tries++;
            worker_refresh_seeds(job, generation);
            sleep_ms(1000);
        }

        mutex_lock(&job->lock);
        if (got != want) {
            job->claimed[k] = 0;
            job->failed = 1;
            job->stop = 1;
            mutex_unlock(&job->lock);
            logmsg("Giving up on %s at byte %ld after %d retries\n", job->filename, off, tries);
            break;
        }
        if (fseek(job->out, off, SEEK_SET) != 0 ||
            fwrite(chunk, 1, (size_t)got, job->out) != (size_t)got || fflush(job->out) != 0) {
            job->claimed[k] = 0;
            job->failed = 1;
            job->stop = 1;
            mutex_unlock(&job->lock);
            logmsg("Cannot write bytes %ld-%ld to %s\n", off, off + got - 1, job->path);
            break;
        }
        if (job->rec && (fseek(job->rec, k, SEEK_SET) != 0 ||
                         fputc('1', job->rec) == EOF || fflush(job->rec) != 0)) {
            job->claimed[k] = 0;
            job->failed = 1;
            job->stop = 1;
            mutex_unlock(&job->lock);
            logmsg("Cannot update resume record for %s\n", job->filename);
            break;
        }
        job->have[k] = 1;
        job->claimed[k] = 0;
        job->done++;
        mutex_unlock(&job->lock);
        mutex_lock(&print_lock);
        logmsg("downloading %ld to %ld bytes of %s from %s %d\n",
               off, off + got, job->filename, from_ip, from_port);
        mutex_unlock(&print_lock);
        announce_download_range(job);
        }
    }
    mutex_lock(&job->lock);
    job->worker_ip[id][0] = '\0';
    job->worker_port[id] = 0;
    mutex_unlock(&job->lock);
    conn_close(&conn);
}

THREAD_FN(download_worker, arg) {
    download_worker_run((download_worker_arg *)arg);
    THREAD_RETURN;
}

/* After GET, a small worker pool downloads distinct chunks from listed peers.
 * Workers prefer different peers when possible, preserve completed chunks in
 * the resume record, and refresh the tracker when a chunk has no reachable peer. */
static void download_from_tracker(const char *track_name, char *body, const char *cache_path) {
    download_job job;
    char filename[256];
    char md5[40];
    char rec_path[512];
    long filesize = 0;
    int nseeds;
    int i;
    int worker_count;
    int started_count = 0;
    thread_t threads[MAX_DOWNLOAD_WORKERS];
    int started[MAX_DOWNLOAD_WORKERS] = {0};
    download_worker_arg args[MAX_DOWNLOAD_WORKERS];

    memset(&job, 0, sizeof job);
    nseeds = parse_seeds(body, filename, sizeof filename, &filesize, job.seeds, 128);
    parse_md5(body, md5);
    if (!safe_name(filename) || filesize <= 0 ||
        path_join(job.path, sizeof job.path, shared_dir, filename) != 0) {
        logmsg("Tracker file has no usable filename\n");
        free(body);
        return;
    }
    if (file_size_of(job.path) == filesize) {
        char actual[33];
        long long sz;
        if (md5[0] == '\0' ||
            (md5_file(job.path, actual, &sz) == 0 && strcmp(actual, md5) == 0)) {
            if (!demo_quiet) {
                logmsg("File %s is already complete\n", filename);
            }
            remove(cache_path);
            free(body);
            return;
        }
    }

    job.out = fopen(job.path, "r+b");
    if (!job.out) {
        job.out = fopen(job.path, "w+b");
    }
    if (!job.out) {
        logmsg("Cannot create %s\n", job.path);
        free(body);
        return;
    }

    job.filesize = filesize;
    job.total = (filesize + MAX_CHUNK - 1) / MAX_CHUNK;
    job.first = ((my_port % START_SPREAD) * job.total) / START_SPREAD;
    job.next_pick = job.first;
    job.done = 0;
    job.nseeds = nseeds;
    snprintf(job.track_name, sizeof job.track_name, "%s", track_name);
    snprintf(job.filename, sizeof job.filename, "%s", filename);
    job.have = (unsigned char *)calloc((size_t)job.total, 1);
    job.claimed = (unsigned char *)calloc((size_t)job.total, 1);
    if (!job.have || !job.claimed) {
        free(job.have);
        free(job.claimed);
        fclose(job.out);
        free(body);
        return;
    }

    /* resume (idea from Rene's version): if a record from an earlier run
       matches this file, skip the chunks we already saved */
    snprintf(rec_path, sizeof rec_path, "cache/%s.rec", filename);
    job.rec = NULL;
    if (file_size_of(rec_path) == job.total) {
        job.rec = fopen(rec_path, "r+b");
    }
    if (job.rec) {
        long i;
        for (i = 0; i < job.total; i++) {
            if (fgetc(job.rec) == '1') {
                job.have[i] = 1;
                job.done++;
            }
        }
        if (job.done > 0 && !demo_quiet) {
            logmsg("Resuming %s: %ld of %ld chunks already saved\n",
                   filename, job.done, job.total);
        }
    } else {
        long i;
        job.rec = fopen(rec_path, "w+b");
        for (i = 0; job.rec && i < job.total; i++) {
            fputc('0', job.rec);
        }
    }
    if (job.rec) {
        fflush(job.rec);
    }
    mutex_init(&job.lock);
    mutex_init(&job.refresh_lock);
    mutex_init(&job.announce_lock);

    worker_count = (job.total < MAX_DOWNLOAD_WORKERS) ? (int)job.total : MAX_DOWNLOAD_WORKERS;
    for (i = 0; i < worker_count; i++) {
        args[i].job = &job;
        args[i].id = i;
        if (thread_start(&threads[i], download_worker, &args[i])) {
            started[i] = 1;
            started_count++;
        }
    }
    if (started_count == 0) {
        logmsg("Could not start download workers; continuing in this thread\n");
        download_worker_run(&args[0]);
    } else {
        for (i = 0; i < worker_count; i++) {
            if (started[i]) {
                thread_join(threads[i]);
            }
        }
    }

    fclose(job.out);
    if (job.rec) {
        fclose(job.rec);
    }
    free(job.have);
    free(job.claimed);

    if (job.done == job.total && !job.failed) {
        char actual[33];
        long long sz;
        if (md5[0] && (md5_file(job.path, actual, &sz) != 0 || strcmp(actual, md5) != 0)) {
            /* Bad data — drop it so we do not advertise or serve holes/zeros. */
            logmsg("File %s finished but the MD5 does not match; discarding\n", filename);
            remove(job.path);
            remove(rec_path);
        } else {
            updatetracker_ex(job.filename, 0, (int)job.filesize, 0);
            remove(cache_path);
            remove(rec_path);
            if (!demo_quiet) {
                logmsg("File %s download complete (%ld bytes, MD5 ok)\n", filename, job.filesize);
            }
        }
    } else {
        logmsg("Download of %s did not finish, it will resume later\n", filename);
    }
    free(body);
}

/* only one thread downloads a given file at a time (from Rene's version) */
static mutex_t active_lock;
static char active_names[8][256];

static int start_active(const char *name) {
    int i;
    int slot = -1;
    mutex_lock(&active_lock);
    for (i = 0; i < 8; i++) {
        if (strcmp(active_names[i], name) == 0) {
            mutex_unlock(&active_lock);
            return 0;
        }
        if (active_names[i][0] == '\0' && slot < 0) {
            slot = i;
        }
    }
    if (slot >= 0) {
        snprintf(active_names[slot], 256, "%s", name);
    }
    mutex_unlock(&active_lock);
    return slot >= 0;
}

static void end_active(const char *name) {
    int i;
    mutex_lock(&active_lock);
    for (i = 0; i < 8; i++) {
        if (strcmp(active_names[i], name) == 0) {
            active_names[i][0] = '\0';
        }
    }
    mutex_unlock(&active_lock);
}

/* gets name.track (from the tracker, or the cached copy if the tracker is down)
   and downloads the file */
static void get_and_download(const char *name, int show) {
    char cache_path[512];
    char *body;

    if (!start_active(name)) {
        logmsg("%s is already being downloaded\n", name);
        return;
    }
    body = get_tracker_file(name, cache_path, sizeof cache_path, show);
    if (!body) {
        size_t len;
        if (path_join(cache_path, sizeof cache_path, "cache", name) != 0 ||
            read_file_all(cache_path, &body, &len) != 0) {
            end_active(name);
            return;
        }
        logmsg("Using the cached tracker file for %s\n", name);
    }
    download_from_tracker(name, body, cache_path);   /* frees body */
    end_active(name);
}

/* resume (from Rene's version): any tracker file still in the cache folder
   means that download never finished, so pick it up again. runs when the
   peer starts and then every update interval */
THREAD_FN(resume_thread, arg) {
    (void)arg;
    for (;;) {
#ifdef _WIN32
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA("cache\\*.track", &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!demo_quiet) {
                    logmsg("Unfinished download found: %s\n", fd.cFileName);
                }
                get_and_download(fd.cFileName, 0);
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
#else
        DIR *dir = opendir("cache");
        if (dir) {
            char names[32][256];
            int n = 0;
            int i;
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL && n < 32) {
                if (ends_with(ent->d_name, ".track") && safe_name(ent->d_name)) {
                    snprintf(names[n++], 256, "%s", ent->d_name);
                }
            }
            closedir(dir);
            for (i = 0; i < n; i++) {
                if (!demo_quiet) {
                    logmsg("Unfinished download found: %s\n", names[i]);
                }
                get_and_download(names[i], 0);
            }
        }
#endif
        sleep_ms(update_interval * 1000);
    }
    THREAD_RETURN;
}

static void do_get(const char *line) {
    char name[256] = "";

    if (sscanf(line, "%*s %255s", name) != 1 || name[0] == '\0') {
        logmsg("Usage: get <filename.track>\n");
        return;
    }
    if (!ends_with(name, ".track")) {
        size_t len = strlen(name);
        if (len + 6 < sizeof name) {
            memcpy(name + len, ".track", 7);
        }
    }
    if (demo_quiet) {
        char shown[256];
        size_t len = strlen(name);
        snprintf(shown, sizeof shown, "%s", name);
        if (len > 6 && ends_with(shown, ".track")) {
            shown[len - 6] = '\0';
        }
        logmsg("GET %s\n", shown);
    }
    get_and_download(name, demo_quiet ? 0 : 1);
}

static int is_list_command(const char *line) {
    char a[32];
    char b[32];
    a[0] = '\0';
    b[0] = '\0';
    if (sscanf(line, "%31s %31s", a, b) < 1) {
        return 0;
    }
    if (str_ieq(a, "list")) {
        return 1;
    }
    return str_ieq(a, "req") && str_ieq(b, "list");
}

static void print_help(void) {
    logmsg(
        "Commands:\n"
        "  list\n"
        "  get <filename.track>\n"
        "  createtracker <file> <size> <description> <md5>\n"
        "  updatetracker <file> <start> <end>\n"
        "  download <filename> <ip> <port>\n"
        "  quit\n");
}

static int handle_command(const char *input) {
    char line[1024];
    char cmd[64];

    snprintf(line, sizeof line, "%s", input);
    unwrap_msg(line);
    if (line[0] == '\0') {
        return 0;
    }
    cmd[0] = '\0';
    sscanf(line, "%63s", cmd);
    if (str_ieq(cmd, "quit") || str_ieq(cmd, "exit")) {
        return 1;
    }
    if (str_ieq(cmd, "help")) {
        print_help();
        return 0;
    }
    if (is_list_command(line)) {
        do_list();
        return 0;
    }
    if (str_ieq(cmd, "createtracker")) {
        char filename[256];
        char description[512];
        char md5[33];
        int filesize;
        int fields;
        char command_ignore[32];

        fields = sscanf(line, "%63s %255s %d %511s %32s",
                        command_ignore, filename, &filesize, description, md5);
        if (fields != 5) {
            logmsg("Usage: createtracker <file> <size> <description> <md5>\n");
            return 0;
        }
        {
            char shared_path[512];
            long long have;
            if (!safe_name(filename) ||
                path_join(shared_path, sizeof shared_path, shared_dir, filename) != 0) {
                logmsg("createtracker needs a file in the shared folder\n");
                return 0;
            }
            have = file_size_of(shared_path);
            if (have != (long long)filesize) {
                logmsg("createtracker requires the full file. Shared size is %lld, not %d (%s)\n",
                       have, filesize, shared_path);
                return 0;
            }
        }
        createtracker(filename, filesize, description, md5);
        return 0;
    }
    if (str_ieq(cmd, "updatetracker")) {
        char filename[256];
        int start = 0;
        int end = 0;
        int fields;
        char command_ignore[32];

        fields = sscanf(line, "%63s %255s %d %d",
                        command_ignore, filename, &start, &end);
        if (fields != 4 || end < start) {
            logmsg("Usage: updatetracker <file> <start> <end>\n");
            return 0;
        }
        updatetracker(filename, start, end);
        return 0;
    }
    if (str_ieq(cmd, "get")) {
        do_get(line);
        return 0;
    }
    if (str_ieq(cmd, "download")) {
        char name[256];
        char ip[64];
        int port = 0;
        if (sscanf(line, "%*s %255s %63s %d", name, ip, &port) != 3) {
            logmsg("Usage: download <filename> <ip> <port>\n");
            return 0;
        }
        do_download(name, ip, port);
        return 0;
    }
    logmsg("Unknown command. Type help.\n");
    return 0;
}

static void print_banner(void) {
    logmsg("Peer ready.\n");
    logmsg("  Tracker: %s:%d\n", tracker_ip, tracker_port);
    logmsg("  Listen port: %d\n", my_port);
    logmsg("  Address: %s\n", my_ip);
    logmsg("  Shared folder: %s\n", shared_dir);
    logmsg("  Update interval: %d seconds\n", update_interval);
    logmsg("  Send delay: %d ms per chunk\n", send_delay_ms);
    logmsg("Type help for commands.\n");
}

int main(int argc, char **argv) {
    net_start();
    get_local_ip(my_ip, sizeof my_ip);
    if (load_config(argv ? argv[0] : NULL) != 0) {
        return 1;
    }
    ensure_dir(shared_dir);
    ensure_dir("cache");
    mutex_init(&refresh_lock);
    mutex_init(&active_lock);
    mutex_init(&print_lock);
    mutex_init(&send_delay_lock);
    demo_quiet = getenv("PEER_DEMO") != NULL;

    if (argc > 1) {
        char line[1024] = "";
        int i;
        for (i = 1; i < argc; i++) {
            size_t used = strlen(line);
            if (used + 2 >= sizeof line) {
                break;
            }
            if (i > 1) {
                line[used++] = ' ';
                line[used] = '\0';
            }
            snprintf(line + strlen(line), sizeof line - strlen(line), "%s", argv[i]);
        }
        handle_command(line);
        return 0;
    }

    if (!demo_quiet) {
        print_banner();
    }
    {
        thread_t t;
        if (thread_start(&t, listen_thread, NULL)) {
            thread_detach(t);
        } else {
            logmsg("Could not start the listen thread\n");
        }
        if (thread_start(&t, resume_thread, NULL)) {
            thread_detach(t);
        }
        if (thread_start(&t, refresh_thread, NULL)) {
            thread_detach(t);
        } else {
            logmsg("Could not start the updatetracker refresh\n");
        }
    }
    sleep_ms(100);

    for (;;) {
        char line[1024];
        if (!demo_quiet) {
            logmsg("peer> ");
        }
        if (!fgets(line, sizeof line, stdin)) {
            break;
        }
        if (handle_command(line)) {
            break;
        }
    }
    return 0;
}
