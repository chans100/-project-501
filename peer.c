/*
 * Peer program.
 *
 * Talks to the tracker with LIST, GET, createtracker, and updatetracker.
 * Listens for other peers and serves shared files 1024 bytes at a time.
 */

#include "netutil.h"

#ifndef _WIN32
#include <dirent.h>
#endif



#define REPLY_CAP (256 * 1024)
#define MAX_CHUNK 1024

static char tracker_ip[64] = "127.0.0.1";
static int tracker_port = 3490;
static int update_interval = 900;
static int my_port = 5001;
static char shared_dir[256] = "shared";
static int send_delay_ms = 0;   /* wait before sending each chunk, from serverThreadConfig.cfg */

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

static int tracker_exchange(const char *msg, char *reply, int cap) {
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
    logmsg(">> %s", msg);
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
    logmsg("<< %s%s", reply, (n > 0 && reply[n - 1] == '\n') ? "" : "\n");
    return n;
}

static void remember_refresh(const char *filename, int start, int end);

static void do_list(void) {
    char reply[REPLY_CAP];
    tracker_exchange("<$REQ LIST>\n", reply, (int)sizeof reply);
}

static void createtracker(char *filename, int filesize, char *description, char *md5) {
    char msg[2048];
    char reply[8192];

    snprintf(msg, sizeof msg,
             "<$createtracker %s %d %s %s 127.0.0.1 %d>\n",
             filename, filesize, description, md5, my_port);
    tracker_exchange(msg, reply, (int)sizeof reply);
    if (strstr(reply, "success") != NULL) {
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

static void updatetracker(char *filename, int start, int end) {
    char msg[2048];
    char reply[8192];

    snprintf(msg, sizeof msg,
             "<$updatetracker %s %d %d 127.0.0.1 %d>\n",
             filename, start, end, my_port);
    tracker_exchange(msg, reply, (int)sizeof reply);
    if (strstr(reply, "success") != NULL) {
        remember_refresh(filename, start, end);
    }
}

/* Re-send the last successful range for each file every update_interval seconds. */
THREAD_FN(refresh_thread, arg) {
    (void)arg;
    logmsg("updatetracker refresh every %d seconds\n", update_interval);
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
        for (i = 0; i < n; i++) {
            logmsg("Periodic updatetracker %s %d-%d\n", copy[i].filename, copy[i].start, copy[i].end);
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
        if (path_join(path, sizeof path, shared_dir, name) != 0 || !(f = fopen(path, "rb"))) {
            send_all(s, "<GET invalid>\n", 14);
            continue;
        }

        /* slow down uploads on purpose. on one machine a big file would
           finish instantly, and the demo needs it to take over 1 min 20 secs */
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
    logmsg("Listening for other peers on port %d\n", my_port);

    for (;;) {
        struct sockaddr_in from;
        socklen_t len = sizeof from;
        thread_t t;
        socket_t c = accept(ls, (struct sockaddr *)&from, &len);
        if (c == SOCK_INVALID) {
            continue;
        }
        logmsg("Peer %s connected\n", inet_ntoa(from.sin_addr));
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

//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
//Edited by Rene Calderon Jr.
/* AutoDownload after GET with resume
   GET saves the tracker and starts download itself.
   every update interval, resume_incomplete() looks in cache for tracker
   files whose file is not complete. Ask tracker for latest copy
   Download only the chunks that are still missing.
   

*/

#define MAX_PEERS 64
#define MAX_DL_THREADS 4
#define MAX_NAMES 256

static mutex_t g_lock;
static char active_names[8][256];

typedef struct
{
    char ip[64];
    int port;
    long long start, end, ts;
    int failed;

}   PeerEnt;


typedef struct
{
    char name[265];
    long long size;
    char md5[40];
    int nchunks;
    PeerEnt peers[MAX_PEERS];
    int npeers;
    unsigned char* done;
    int ndone;
    int scan;
    FILE *part;
    FILE *rec;
    long hdr_len;

}   Download;

typedef struct
{
    Download *d;
    int id;

}   WorkerArg;

static int seek64(FILE *f, long long off)
{
#ifdef _WIN32
    return _fseeki64(f, off, SEEK_SET);
#else
    return fseeko(f, (off_t)off, SEEK_SET);
#endif
}

static void cache_file(char *out, size_t cap, const char *name, const char *ext)
{
    snprintf(out, cap, "cache/%s%s", name, ext);

}

static void shared_file(char* out, size_t cap, const char* name, const char* ext)
{
    snprintf(out, cap, "%s/%s%s", shared_dir, name, ext);
}

static void strip_suffix(char *name, const char *suffix)
{
    size_t n = strlen(name), m = strlen(suffix);
    if (n > m && strcmp(name + n - m, suffix) == 0)
    {
        name[n - m] = '\0';

    }
}

static int list_dir(const char *dir, const char *suffix, char names[][256], int cap)
{

    int count = 0;
#ifdef _WIN32
    char pattern[512];
    WIN32_FIND_DATAA fd;
    HANDLE h;

    snprintf(pattern, sizeof pattern, "%s\\*", dir);

    h = FindFirstFileA(pattern, &fd);

    if (h == INVALID_HANDLE_VALUE)
    {
        return 0;
    }
    do
    {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !ends_with(fd.cFileName, suffix))
        {
            continue;
        }
        if (count >= cap)
        {
            break;

        }
        snprintf(names[count], 256, "%s", fd.cFileName);
        count++;

    } while (FindNextFileA(h, &fd));

    FindClose(h);
#else
    DIR *d = opendir(dir);
    struct dirent *e;

    if (!d)
    {
        return 0;
    }
    while ((e = readdir(d)) != NULL)
    {
        if (e->d_name[0] == '.' || !ends_with(e->d_name, suffix))
        {
            continue;
        }
        if (count >= cap)
        {
            break;
        }
        snprintf(names[count], 256, "%s", e->d_name);
        count++;
    }
    closedir(d);

#endif // _WIN32
    return count;

}

//read filesize, md5 and peer lines
static int parse_tracker(const char* text, Download* d)
{
    const char* p = text;
    d->size = -1;
    d->md5[0] = '\0';
    d->npeers = 0;

    while (*p)
    {
        char line[512];
        size_t n = strcspn(p, "\n");
        size_t m = n < sizeof line - 1 ? n : sizeof line - 1;
        memcpy(line, p, m);
        line[m] = '\0';
        p += n;
        if (*p == '\n')
        {
            p++;
        }

        trim_inplace(line);
        if (line[0] == '\0' || line[0] == '#')
        {
            continue;
        }

        if (strncmp(line, "Filesize:", 9) == 0 || strncmp(line, "Fizesize:", 9) == 0)
        {
            d->size = atoll(line + 9);
        }
        else if
            (strncmp(line, "MD5: ", 4) == 0)
        {
            sscanf(line + 4, "%39s", d->md5);
        }
        else if
            (strncmp(line, "Filename: ", 9) == 0 || strncmp(line, "Description", 11) == 0)
        {
            continue;
        }
        else if
            (d->npeers < MAX_PEERS)
        {
            PeerEnt e;
            memset(&e, 0, sizeof e);
            if (sscanf(line, "%63[^:]:%d:%lld:%lld:%lld", e.ip, &e.port, &e.start, &e.end, &e.ts) == 5)
            {
                d->peers[d->npeers++] = e;
            }
        }

    }
    return d->size >= 0 && d->md5[0] != '\0';

}

//Peer resisters itself so skip entry
static int is_self(const PeerEnt* e)
{
    return e->port == my_port && strcmp(e->ip, "127.0.0.1") == 0;
}

//Open or Create the progress record and the .part file. Otherwise download starts from scratch

static int open_state(Download* d, int* resumed)
{
    char rec_p[600], part_p[600], expect[256], got[256];
    unsigned char block[4096];
    int i;

    cache_file(rec_p, sizeof rec_p, d->name, ".rec");
    shared_file(part_p, sizeof part_p, d->name, ".part");
    d->nchunks = (int)((d->size + MAX_CHUNK - 1) / MAX_CHUNK);
    d->done = (unsigned char*)calloc((size_t)d->nchunks + 1, 1);
    if (!d->done)
    {
        return -1;
    }
    *resumed = 0;
    snprintf(expect, sizeof expect, "REC %lld %s %d\n", d->size, d->md5, d->nchunks);

    d->rec = fopen(rec_p, "r+b");

    if (d->rec)
    {
        if (fgets(got, sizeof got, d->rec) && strcmp(got, expect) == 0 && (d->part = fopen(part_p, "r+b")) != NULL)
    {
        unsigned char* bits = (unsigned char*)malloc((size_t)d->nchunks + 1);
        if (bits && fread(bits, 1, (size_t)d->nchunks, d->rec) == (size_t)d->nchunks)
        {
            for (i = 0; i < d->nchunks; i++)
            {
                if (bits[i] == '1')
                {
                    d->done[i] = 2;
                    d->ndone++;
                }
            }
            free(bits);
            d->hdr_len = (long)strlen(expect);
            *resumed = 1;
            return 0;
        }
        free(bits);
        fclose(d->part);
        d->part = NULL;

    }
        fclose(d->rec);
        d->rec = NULL;
        memset(d->done, 0, (size_t)d->nchunks + 1);
        d->ndone = 0;
        logmsg("Saved Progress for %s does not match the tracker; Starting Over\n", d->name);
    }

    d->rec = fopen(rec_p, "w+b");
    d->part = fopen(part_p, "w+b");
    if (!d->rec || !d->part)
    {
        return -1;
    }

    fputs(expect, d->rec);
    memset(block, '0', sizeof block);
    
    for (i = 0; i < d->nchunks; i += (int)sizeof block)
    {
        int left = d->nchunks - i;
        fwrite(block, 1, (size_t)(left < (int)sizeof block ? left : (int)sizeof block), d->rec); 
    }
    fflush(d->rec);
    d->hdr_len = (long)strlen(expect);
    return 0;

}

static int save_chunk(Download* d, int c, const unsigned char* buf, int len)
{
    int ok;
    mutex_lock(&g_lock);
    ok = seek64(d->part, (long long)c * MAX_CHUNK) == 0 && fwrite(buf, 1, (size_t)len, d->part) == (size_t)len && fflush(d->part) == 0;

    if (ok)
    {
        fseek(d->rec, d->hdr_len + c, SEEK_SET);
        fputc('1', d->rec);
        fflush(d->rec);
        d->done[c] = 2;
        d->ndone++;
    }

    mutex_unlock(&g_lock);
    return ok ? 0 : 1;

}

//Thread take chunks in orders

static int claim_chunk(Download* d)
{
    int i, got = -1;
    mutex_lock(&g_lock);
    for (i = d->scan; i < d->nchunks; i++)
    {
        if (d->done[i] == 0)
        {
            d->done[i] = 1;
            d->scan = i + 1;
            got = i;
            break;
        }
    }
    mutex_unlock(&g_lock);
    return got;

}


static void release_chunk(Download* d, int c)
{

    mutex_lock(&g_lock);
    d->done[c] = 0;
    if (c < d->scan)
    {
        d->scan = c;
    }
    mutex_unlock(&g_lock);

}

static int pick_peer(Download* d, long long off, int len, int id)
{
    int cand[MAX_PEERS], k = 0, i, j;
    mutex_lock(&g_lock);
    for (i = 0; i < d->npeers; i++)
    {
        PeerEnt* e = &d->peers[i];
        long long end;
        if (e->failed || is_self(e))
        {
            continue;
        }

        end = (e->end >= d->size - 1) ? d->size : e->end;
            if (e->start <= off && off + len <= end)
            {
                cand[k++] = i;
            }

    }
    for (i = 1; i < k; i++)
    {
        int v = cand[i];
        for (j = i - 1; j >= 0 && d->peers[cand[j]].ts < d->peers[v].ts; j--)
        {
            cand[j + 1] = cand[j];
        }
        cand[j + 1] = v;
    }
    mutex_unlock(&g_lock);
    return k ? cand[id % k] : -1;

}

static void mark_failed(Download* d, int p)
{
    mutex_lock(&g_lock);
    d->peers[p].failed = 1;
    mutex_unlock(&g_lock);
}

//Ask peer for one chunk: <GET name start size>

static int fetch_chunk(socket_t s, const char* name, long long off, int len, unsigned char* buf)
{
    char req[400], line[128];
    int n = 0;
    snprintf(req, sizeof req, "<GET %s %lld %d>\n", name, off, len);

    if (send_all(s, req, (int)strlen(req)) < 0 || recv_line(s, line, sizeof line) < 0)
    {
        return -1;
    }
    if (sscanf(line, "<REP CHUNK %d>", &n) != 1 || n != len)
    {
        return -1;
    }
    return recv_all(s, buf, len) < 0 ? -1 : 0;

}


//Download thread: take missing chunk, fetch it from peer and save it

THREAD_FN(dl_worker, arg)
{

    WorkerArg* wa = (WorkerArg*)arg;
    Download* d = wa->d;
    socket_t s = SOCK_INVALID;
    int cur = -1;
    unsigned char buf[MAX_CHUNK];

    for (;;)
    {
        int c = claim_chunk(d);
        long long off;
        int len, ok = 0;
        if (c < 0)
        {
            break;
        }

        off = (long long)c * MAX_CHUNK;
        len = (int)(d->size - off < MAX_CHUNK ? d->size - off : MAX_CHUNK);

        for (;;)
        {
            int p = pick_peer(d, off, len, wa->id);
            if (p < 0)
            {
                break;
            }
            if (cur != p)
            {
                if (s != SOCK_INVALID)
                {
                    close_socket(s);
                    s = SOCK_INVALID;
                }
                s = connect_to(d->peers[p].ip, d->peers[p].port);
                if (s == SOCK_INVALID)
                {
                    logmsg("Peer %s %d is not answering, trying another \n", d->peers[p].ip, d->peers[p].port);
                    mark_failed(d, p);
                    continue;
                }
                cur = p;
                logmsg("File %s requested from %s %d\n", d->name, d->peers[p].ip, d->peers[p].port);

            }



            if (fetch_chunk(s, d->name, off, len, buf) == 0)
            {
                ok = save_chunk(d, c, buf, len) == 0;
                if (ok && (d->nchunks <= 2048 || c % 128 == 0))
                {
                    logmsg("DOWNLOADING %lld to %lld bytes of %s from %s %d\n", off, off + len - 1, d->name, d->peers[p].ip, d->peers[p].port);

                }
                break;
            }
            close_socket(s);
            s = SOCK_INVALID;
            cur = -1;
            mark_failed(d, p);

        }
        if (!ok)
        {
            release_chunk(d, c);
            break;
        }

    }
        if (s != SOCK_INVALID)
        {
            close_socket(s);
        }
    

        THREAD_RETURN;

}

//Delete Cached tracker
static void cleanup_cache(const char* name)
{
    char p[600];
    cache_file(p, sizeof p, name, ".track");
    remove(p);
    cache_file(p, sizeof p, name, ".rec");
    remove(p);
}

//DOWNLOAD WHEN COMPLETE
static int run_download(const char* name, const char* text)
{
    Download* d = (Download*)calloc(1, sizeof * d);
    thread_t th[MAX_DL_THREADS];
    WorkerArg wa[MAX_DL_THREADS];
    char rec_p[600], part_p[600], final_p[600], got[33];
    int resumed = 0, i, elig = 0, started = 0, rc = -1;

    if (!d)
    {
        return -1;

    }

    snprintf(d->name, sizeof d->name, "%s", name);

    if (!parse_tracker(text, d))
    {
        logmsg("TRACKER FILE FOR %s IS MALFORMED\n", name);
        free(d);
        return -1;
    }

    if (open_state(d, &resumed) != 0)
    {
        logmsg("Cannot create download files for %s\n", name);

        if (d->part)
        {
            fclose(d->part);
        }
        if (d->rec)
        {
            fclose(d->rec);
        }
        free(d->done);
        free(d);
        return -1;
    }

    cache_file(rec_p, sizeof rec_p, name, ".rec");
    shared_file(part_p, sizeof part_p, name, ".part");
    shared_file(final_p, sizeof final_p, name, "");

    if (resumed)
    {
        logmsg("Resuming %s: %d of %d chunks already saved, %d to go\n", name, d->ndone, d->nchunks, d->nchunks - d->ndone);

    }
    else
    {
        logmsg("Downloading %s (%lld bytes, %d chunks)\n", name, d->size, d->nchunks);
    }
    if (d->ndone < d->nchunks)
    {
        for (i = 0; i < d->npeers; i++)
        {
            if (!is_self(&d->peers[i]))
            {
                elig++;
            }
        }
        if (elig == 0)
        {
            logmsg("No other peers are listed for %s yet; will retry later\n", name);

        }
        else
        {
            int nt = elig < MAX_DL_THREADS ? elig : MAX_DL_THREADS;

            for (i = 0; i < nt; i++)
            {
                wa[i].d = d;
                wa[i].id = i;

                if (thread_start(&th[started], dl_worker, &wa[i]))
                {
                    started++;

                }
            }
            for (i = 0; i < started; i++)
            {
                thread_join(th[i]);
            }

        }
    }

    fclose(d->part);
    fclose(d->rec);

    if (d->ndone == d->nchunks)
    {
        if (md5_file(part_p, got, NULL) != 0 || !str_ieq(got, d->md5))
        {
            logmsg("MD5 mismatch for %s (got %s, tracker says %s); starting over next time\n", name, got, d->md5);
            remove(part_p);
            remove(rec_p);
            rc = -1;

        }
        else
        {
            remove(final_p);

            if (rename(part_p, final_p) != 0)
            {
                logmsg("Cannot move %s into place\n", part_p);

                rc = -1;
            }
          else
         {
        //File is complete and verified: Delete the cached tracker

        cleanup_cache(name);
        logmsg("FILE %s DOWNLOAD COMPLETE (%lld bytes, MD5 OK). CACHED TRACKER DELETED.\n", name, d->size);
        updatetracker((char*)name, 0, (int)d->size);
        rc = 0;

         }
        }
    }

    else
    {
        logmsg("%s is incomplete: %d of %d chunks saved. Progress kept; it will resume automatically. \n", name, d->ndone, d->nchunks);
        rc = 1;
    }

    free(d->done);
    free(d);
    return rc;


}

static int acquire(const char* name)
{
    int i, slot = -1, ok = 1;
    mutex_lock(&g_lock);

    for (i = 0; i < 8; i++)
    {
        if (active_names[i][0] == '\0')
        {
            if (slot < 0)
            {
                slot = i;
            }
        }
        else if (strcmp(active_names[i], name) == 0)
        {
            ok = 0;

        }
    }

    if (ok && slot >= 0)
    {
        snprintf(active_names[slot], 256, "%s", name);

    }
    else
    {
        ok = 0;
    }


        mutex_unlock(&g_lock);
        return ok;

    
}

static void release(const char* name)
{
    int i;
    mutex_lock(&g_lock);
    
    for (i = 0; i < 8; i++)
    {
        if (strcmp(active_names[i], name) == 0)
        {
            active_names[i][0] = '\0';
        }
    }
    mutex_unlock(&g_lock);
}


//GET <name>.track from tracker

static int fetch_tracker_to_cache(const char* name, char** out_body, size_t* out_len)
{
    char msg[512];
    char* reply;
    char* body = NULL;
    size_t body_len = 0;
    char claimed[40] = "";
    char actual[33];
    char cpath[512];
    int n;

    reply = (char*)malloc(REPLY_CAP);
    if (!reply)
    {
        return -1;
    }

    snprintf(msg, sizeof msg, "<$GET %s>\n", name);
    n = tracker_exchange(msg, reply, REPLY_CAP);

    if (n < 0)
    {
        free(reply);
        return -1;
    }
    if (strstr(reply, "ferr") != NULL && strstr(reply, "REP GET BEGIN") == NULL)
    {
        logmsg("GET failed for %s\n", name);
        free(reply);
        return -1;
    }
    if (extract_get_body(reply, &body, &body_len, claimed, sizeof claimed) != 0)
    {
        logmsg("Malformed GET Reply for %s\n", name);
        free(reply);
        return -1;

    }
    free(reply);

    md5_buffer(body, body_len, actual);

    if (claimed[0] && strcmp(claimed, actual) != 0)
    {
        logmsg("GET MD5 mismatch for %s (got %s, expected %s)\n", name, actual, claimed);
        free(body);
        return -1;
    }
    ensure_dir("cache");

    if (path_join(cpath, sizeof cpath, "cache", name) != 0 || write_file_all(cpath, body, body_len) != 0)
    {
        logmsg("Cannot save tracker file to cache\n");
        free(body);
        return -1;

    }

    logmsg("Saved Tracker File to %s (MD5 ok)\n", cpath);
    *out_body = body;
    *out_len = body_len;
    return 0;

}


static int download_by_name(const char* name)
{
    char tname[300], final_p[600], cpath[600];
    char* body = NULL;
    size_t len = 0;
    int rc;

    if (!safe_name(name))
    {
        logmsg("Bad file name: %s\n", name);
        return -1;

    }
    if (!acquire(name))
    {
        logmsg("%s is already being downloaded\n", name);
        return 1;
    }
    shared_file(final_p, sizeof final_p, name, "");
    if (file_size_of(final_p) >= 0)
    {
        logmsg("%s is already complete in %s\n", name, shared_dir);
        cleanup_cache(name);
        release(name);
        return 0;

    }
    snprintf(tname, sizeof tname, "%s.track", name);

    if(fetch_tracker_to_cache(tname,&body, &len) != 0)
    {
        cache_file(cpath, sizeof cpath, name, ".track");
        if (read_file_all(cpath, &body, &len) != 0)
        {
            logmsg("Cannot get a tracker file for %s and there is no cached copy\n", name);
            release(name);
            return -1;
        }
        logmsg("Using the cached tracker file for %s\n", name);

    }
    rc = run_download(name, body);
    free(body);
    release(name);
    return rc;

}


//Look in cache for tracker files whose file is not complete

static void resume_incomplete(void)
{

    char (*names)[256] = (char (*)[256])malloc((size_t)MAX_NAMES * 256);
    int n, i;
    if (!names)
    {
        return;
    }

    n = list_dir("cache", ".track", names, MAX_NAMES);

    for (i = 0; i < n; i++)
    {
        char final_p[600];
        strip_suffix(names[i], ".track");
        shared_file(final_p, sizeof final_p, names[i], "");

        if (file_size_of(final_p) >= 0)
        {
            cleanup_cache(names[i]);
            continue;
        }
        logmsg("Unfinished download found: %s\n", names[i]);
        download_by_name(names[i]);

    }
    free(names);
}

THREAD_FN(resume_thread, arg)
{
    (void)arg;
    resume_incomplete();
    for (;;)
    {
        int s;
        for (s = 0; s < update_interval; s++)
        {
            sleep_ms(1000);
        }
        resume_incomplete();
    }
    THREAD_RETURN;

}


 // Get <Filename.track>: fetch the tracker and then download from it peers

static void do_get(const char* line)
{

    char name[256] = "";

    if (sscanf(line, "%*s %255s", name) != 1 || name[0] == '\0')
    {
        logmsg("Usage: Get <filename.track>\n");
        return;
    }
    strip_suffix(name, ".track");
    download_by_name(name);

}


/*
static void do_get(const char *line) {
    char name[256] = "";
    char msg[512];
    char *reply;
    char *body = NULL;
    size_t body_len = 0;
    char claimed[40] = "";
    char actual[33];
    char cache_path[512];
    int n;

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

    reply = (char *)malloc(REPLY_CAP);
    if (!reply) {
        return;
    }
    snprintf(msg, sizeof msg, "<$GET %s>\n", name);
    n = tracker_exchange(msg, reply, REPLY_CAP);
    if (n < 0) {
        free(reply);
        return;
    }
    if (strstr(reply, "ferr") != NULL && strstr(reply, "REP GET BEGIN") == NULL) {
        logmsg("GET failed for %s\n", name);
        free(reply);
        return;
    }
    if (extract_get_body(reply, &body, &body_len, claimed, sizeof claimed) != 0) {
        logmsg("Malformed GET reply for %s\n", name);
        free(reply);
        return;
    }
    free(reply);

    md5_buffer(body, body_len, actual);
    if (claimed[0] && strcmp(claimed, actual) != 0) {
        logmsg("GET MD5 mismatch for %s (got %s, expected %s)\n", name, actual, claimed);
        free(body);
        return;
    }

    ensure_dir("cache");
    if (path_join(cache_path, sizeof cache_path, "cache", name) != 0 ||
        write_file_all(cache_path, body, body_len) != 0) {
        logmsg("Cannot save tracker file to cache\n");
        free(body);
        return;
    }
    free(body);
    logmsg("Saved tracker file to %s (MD5 ok)\n", cache_path);
}

*/

//~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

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
    logmsg("  Shared folder: %s\n", shared_dir);
    logmsg("  Update interval: %d seconds\n", update_interval);
    logmsg("  Send delay: %d ms per chunk\n", send_delay_ms);
    logmsg("Type help for commands.\n");
}

int main(int argc, char **argv) {
    net_start();
    if (load_config(argv ? argv[0] : NULL) != 0) {
        return 1;
    }
    ensure_dir(shared_dir);
    ensure_dir("cache");
    mutex_init(&refresh_lock);
    mutex_init(&g_lock);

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

    print_banner();
    {
        thread_t t;
        if (thread_start(&t, listen_thread, NULL)) {
            thread_detach(t);
        } else {
            logmsg("Could not start the listen thread\n");
        }
        if (thread_start(&t, resume_thread, NULL))
        {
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
        logmsg("peer> ");
        if (!fgets(line, sizeof line, stdin)) {
            break;
        }
        if (handle_command(line)) {
            break;
        }
    }
    return 0;
}
