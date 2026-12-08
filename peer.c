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
static void refresh_shared_files(void);

static void do_list(void) {
    char reply[REPLY_CAP];
    tracker_exchange("<REQ LIST>\n", reply, (int)sizeof reply);
}

static void createtracker(char *filename, int filesize, char *description, char *md5) {
    char msg[2048];
    char reply[8192];

    snprintf(msg, sizeof msg,
             "<createtracker %s %d %s %s %s %d>\n",
             filename, filesize, description, md5, my_ip, my_port);
    tracker_exchange(msg, reply, (int)sizeof reply);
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

static void updatetracker(char *filename, int start, int end) {
    char msg[2048];
    char reply[8192];

    snprintf(msg, sizeof msg,
             "<updatetracker %s %d %d %s %d>\n",
             filename, start, end, my_ip, my_port);
    tracker_exchange(msg, reply, (int)sizeof reply);
    if (strstr(reply, "succ") != NULL) {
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
        refresh_shared_files();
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
        if (!safe_name(fd.cFileName)) {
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
        if (!safe_name(ent->d_name)) {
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

static int pull_chunk(const char *ip, int port, const char *name, long offset, int size, char *buf) {
    socket_t s;
    char req[512];
    char line[256];
    int n = 0;
    s = connect_to(ip, port);
    if (s == SOCK_INVALID) {
        return -1;
    }
    snprintf(req, sizeof req, "<GET %s %ld %d>\n", name, offset, size);
    if (send_all(s, req, (int)strlen(req)) < 0 || recv_line(s, line, sizeof line) < 0) {
        close_socket(s);
        return -1;
    }
    if (sscanf(line, "<REP CHUNK %d>", &n) != 1 || n <= 0 || n > size) {
        close_socket(s);
        return -1;
    }
    if (recv_all(s, buf, n) < 0) {
        close_socket(s);
        return -1;
    }
    close_socket(s);
    return n;
}

/* After GET, pull the shared file from the newest peer that has each chunk. */
static void download_from_tracker(const char *body, const char *cache_path) {
    seed_t seeds[128];
    char filename[256];
    long filesize = 0;
    int n;
    long off = 0;
    char path[512];
    FILE *out;

    n = parse_seeds(body, filename, sizeof filename, &filesize, seeds, 128);
    if (!safe_name(filename) || filesize < 0) {
        logmsg("Tracker file has no usable filename\n");
        return;
    }
    if (path_join(path, sizeof path, shared_dir, filename) != 0) {
        return;
    }
    if (filesize == 0 || file_size_of(path) == filesize) {
        logmsg("File %s is already complete\n", filename);
        remove(cache_path);
        return;
    }
    out = fopen(path, "wb");
    if (!out) {
        logmsg("Cannot create %s\n", path);
        return;
    }
    while (off < filesize) {
        int want = MAX_CHUNK;
        int got = -1;
        int order[128];
        int norder = 0;
        int i;
        char chunk[MAX_CHUNK];
        if ((long)want > filesize - off) {
            want = (int)(filesize - off);
        }
        for (i = 0; i < n; i++) {
            int j;
            if (seeds[i].start > off || seeds[i].end < off + want) {
                continue;
            }
            j = norder;
            while (j > 0 && seeds[order[j - 1]].ts < seeds[i].ts) {
                order[j] = order[j - 1];
                j--;
            }
            order[j] = i;
            norder++;
        }
        if (norder == 0) {
            logmsg("No peer has bytes %ld to %ld of %s\n", off, off + want - 1, filename);
            break;
        }
        for (i = 0; i < norder; i++) {
            seed_t *s = &seeds[order[i]];
            logmsg("Downloading %ld to %ld bytes of %s from %s %d\n",
                   off, off + want - 1, filename, s->ip, s->port);
            got = pull_chunk(s->ip, s->port, filename, off, want, chunk);
            if (got == want) {
                break;
            }
            logmsg("Peer %s %d did not send that chunk\n", s->ip, s->port);
            got = -1;
        }
        if (got != want || fwrite(chunk, 1, (size_t)got, out) != (size_t)got) {
            logmsg("Download of %s stopped at byte %ld\n", filename, off);
            break;
        }
        off += got;
        updatetracker(filename, 0, (int)off);
    }
    fclose(out);
    if (off == filesize) {
        remove(cache_path);
        logmsg("File %s download complete (%ld bytes)\n", filename, filesize);
    } else {
        logmsg("Download of %s failed\n", filename);
    }
}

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
    snprintf(msg, sizeof msg, "<GET %s>\n", name);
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
    logmsg("Saved tracker file to %s (MD5 ok)\n", cache_path);
    download_from_tracker(body, cache_path);
    free(body);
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
