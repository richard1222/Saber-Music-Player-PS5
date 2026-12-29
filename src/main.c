/* Saber Music Player — PS5 app tile (ps5link title, not a payload).
   Launched from the home screen; serves the Neon Lounge web player on
   port 8734 (open http://192.168.1.103:8734 on phone/PC). Audio plays
   in the viewing browser, not through PS5 speakers. MP3 scan is
   best-effort: a sandboxed title may not see /data or /mnt, in which
   case the track list is empty and the radio stations still work.
   Single-threaded iterative server: no fork(), no pthread — the fork
   framework crashed FW 14.42 (SaberTemp/ControllerTester, 2026-12-26).
   opendir() is confirmed broken in ps5link titles; directory scan uses
   open()+getdents() instead. All system/libc calls declared by hand;
   only names in the ps5link catalog are imported. */
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

extern void *malloc(size_t);
extern void *realloc(void *, size_t);
extern void free(void *);
extern void *memcpy(void *, const void *, size_t);
extern void *memset(void *, int, size_t);
extern size_t strlen(const char *);
extern int strcmp(const char *, const char *);
extern int strncmp(const char *, const char *, size_t);
extern int strcasecmp(const char *, const char *);
extern char *strchr(const char *, int);
extern char *strrchr(const char *, int);
extern int snprintf(char *, size_t, const char *, ...);
extern int vsnprintf(char *, size_t, const char *, va_list);
extern int sscanf(const char *, const char *, ...);
extern int atoi(const char *);
extern int open(const char *, int, ...);
extern int close(int);
extern long read(int, void *, size_t);
extern long lseek(int, long, int);
extern int getdents(int, char *, int);
extern int socket(int, int, int);
extern int bind(int, const void *, unsigned int);
extern int listen(int, int);
extern int accept(int, void *, unsigned int *);
extern long send(int, const void *, size_t, int);
extern long recv(int, void *, size_t, int);
extern int shutdown(int, int);
extern long write(int, const void *, size_t);
extern int mkdir(const char *, int);
extern int sceKernelSendNotificationRequest(int, void *, size_t, int);

#include "page.h"

#define PORT 8734
#define PATH_MAX 1024
#define MAX_TRACKS 2000
#define MAX_DEPTH 6
#define MAX_DIRS 6000
#define O_RDONLY 0
#define O_DIRECTORY 0x00020000
#define SEEK_SET 0
#define SEEK_END 2
#define DT_DIR 4
#define DT_REG 8

static void notify(const char *fmt, ...) {
  static char req[3120];
  va_list ap;
  memset(req, 0, sizeof req);
  va_start(ap, fmt);
  vsnprintf(req + 45, 3075, fmt, ap);
  va_end(ap);
  sceKernelSendNotificationRequest(0, req, sizeof req, 0);
}

/* ---- growable string ---- */
typedef struct { char *buf; size_t len, cap; } sb_t;
static void sb_put(sb_t *s, const char *data, size_t n) {
  if (s->len + n + 1 > s->cap) {
    size_t cap = s->cap ? s->cap : 4096;
    while (s->len + n + 1 > cap) cap *= 2;
    s->buf = realloc(s->buf, cap);
    s->cap = cap;
  }
  memcpy(s->buf + s->len, data, n);
  s->len += n;
  s->buf[s->len] = 0;
}
static void sb_str(sb_t *s, const char *z) { sb_put(s, z, strlen(z)); }
static void sb_fmt(sb_t *s, const char *fmt, ...) {
  char tmp[2048];
  va_list ap; va_start(ap, fmt);
  vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  sb_str(s, tmp);
}
static void sb_json_str(sb_t *s, const char *z) {
  sb_str(s, "\"");
  for (const unsigned char *p = (const unsigned char *)z; *p; p++) {
    if (*p == '"' || *p == '\\') { char b[2] = {'\\', (char)*p}; sb_put(s, b, 2); }
    else if (*p < 0x20) sb_fmt(s, "\\u%04x", *p);
    else sb_put(s, (const char *)p, 1);
  }
  sb_str(s, "\"");
}

/* ---- HTTP helpers ---- */
static int send_all(int fd, const void *buf, size_t n) {
  const char *p = buf;
  while (n) {
    long w = send(fd, p, n, 0);
    if (w <= 0) return -1;
    p += w; n -= (size_t)w;
  }
  return 0;
}
static void send_status(int fd, int code, const char *ctype, long long len) {
  char hdr[512];
  const char *msg = code == 200 ? "OK" : code == 206 ? "Partial Content" :
                    code == 404 ? "Not Found" : "Error";
  int n = snprintf(hdr, sizeof hdr,
    "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %lld\r\n"
    "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
    code, msg, ctype, len);
  send_all(fd, hdr, (size_t)n);
}
static void send_body(int fd, const char *ctype, const char *body, size_t len) {
  send_status(fd, 200, ctype, (long long)len);
  send_all(fd, body, len);
}
static void send_404(int fd) {
  const char *b = "not found\n";
  send_status(fd, 404, "text/plain", (long long)strlen(b));
  send_all(fd, b, strlen(b));
}

static void serve_file(int fd, const char *path, const char *range_hdr, const char *ctype) {
  int f = open(path, O_RDONLY);
  if (f < 0) { send_404(fd); return; }
  long long size = (long long)lseek(f, 0, SEEK_END);
  if (size < 0) { close(f); send_404(fd); return; }
  long long start = 0, end = size - 1;
  int partial = 0;
  if (range_hdr) {
    long long a = -1, b = -1;
    if (sscanf(range_hdr, "bytes=%lld-%lld", &a, &b) >= 1 && a >= 0) {
      start = a;
      if (b >= a) end = b;
      if (end >= size) end = size - 1;
      partial = 1;
    }
  }
  if (start > end || start >= size) { close(f); send_404(fd); return; }
  char hdr[640];
  int n;
  if (partial)
    n = snprintf(hdr, sizeof hdr,
      "HTTP/1.1 206 Partial Content\r\nContent-Type: %s\r\n"
      "Content-Length: %lld\r\nContent-Range: bytes %lld-%lld/%lld\r\n"
      "Accept-Ranges: bytes\r\nConnection: close\r\n\r\n",
      ctype, end - start + 1, start, end, size);
  else
    n = snprintf(hdr, sizeof hdr,
      "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
      "Content-Length: %lld\r\nAccept-Ranges: bytes\r\n"
      "Connection: close\r\n\r\n", ctype, size);
  send_all(fd, hdr, (size_t)n);
  lseek(f, (long)start, SEEK_SET);
  long long left = end - start + 1;
  static char buf[65536];
  while (left > 0) {
    long r = read(f, buf, left < (long long)sizeof buf ? (size_t)left : sizeof buf);
    if (r <= 0) break;
    if (send_all(fd, buf, (size_t)r) != 0) break;
    left -= r;
  }
  close(f);
}

static int has_ext(const char *name, const char *ext) {
  size_t a = strlen(name), b = strlen(ext);
  return a > b && strcasecmp(name + a - b, ext) == 0;
}

/* ---- MP3 scan via getdents (opendir is broken in titles) ---- */
typedef struct { char path[PATH_MAX]; char cover[PATH_MAX]; char lyrics[PATH_MAX];
  long long size; } track_t;
static int file_exists(const char *path) {
  int f = open(path, O_RDONLY);
  if (f < 0) return 0;
  close(f);
  return 1;
}
static void sidecars(track_t *t) {
  t->cover[0] = 0; t->lyrics[0] = 0;
  char base[PATH_MAX];
  snprintf(base, sizeof base, "%s", t->path);
  char *dot = strrchr(base, '.');
  if (dot) *dot = 0;
  const char *cov_ext[] = {".jpg", ".png", ".jpeg", NULL};
  for (int i = 0; cov_ext[i] && !t->cover[0]; i++) {
    char cand[PATH_MAX];
    if (snprintf(cand, sizeof cand, "%s%s", base, cov_ext[i]) < (int)sizeof cand &&
        file_exists(cand))
      snprintf(t->cover, PATH_MAX, "%s", cand);
  }
  if (!t->cover[0]) {
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", t->path);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    const char *names[] = {"cover.jpg", "cover.png", "folder.jpg", "folder.png", NULL};
    for (int i = 0; names[i] && !t->cover[0]; i++) {
      char cand[PATH_MAX];
      if (snprintf(cand, sizeof cand, "%s/%s", dir, names[i]) < (int)sizeof cand &&
          file_exists(cand))
        snprintf(t->cover, PATH_MAX, "%s", cand);
    }
  }
  char cand[PATH_MAX];
  if (snprintf(cand, sizeof cand, "%s.lrc", base) < (int)sizeof cand &&
      file_exists(cand))
    snprintf(t->lyrics, PATH_MAX, "%s", cand);
}
static track_t tracks[MAX_TRACKS];
static int ntracks;
static int dirs_visited;

/* FreeBSD/Orbis dirent: u32 fileno, u16 reclen, u8 type, u8 namlen, name[] */
static void scan_dir(const char *dir, int depth) {
  if (depth > MAX_DEPTH || ntracks >= MAX_TRACKS || dirs_visited >= MAX_DIRS)
    return;
  int fd = open(dir, O_RDONLY | O_DIRECTORY);
  if (fd < 0) return;
  dirs_visited++;
  static char buf[32768];
  int n;
  while ((n = getdents(fd, buf, (int)sizeof buf)) > 0) {
    int off = 0;
    while (off + 8 <= n && ntracks < MAX_TRACKS) {
      unsigned char *e = (unsigned char *)buf + off;
      unsigned int reclen = e[4] | (e[5] << 8);
      unsigned int type = e[6];
      unsigned int namlen = e[7];
      if (reclen < 8 || off + (int)reclen > n) { off = n; break; }
      char name[256];
      if (namlen > 255) namlen = 255;
      memcpy(name, e + 8, namlen);
      name[namlen] = 0;
      off += (int)reclen;
      if (name[0] == '.' || name[0] == 0) continue;
      char path[PATH_MAX];
      if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path)
        continue;
      if (type == DT_DIR) {
        if (!strcmp(name, "homebrew") || !strcmp(name, "etaHEN") ||
            !strcmp(name, "ps5-theme") || !strcmp(name, "appmeta") ||
            !strcmp(name, "nexHEN") || !strcmp(name, "shadowmount"))
          continue;
        scan_dir(path, depth + 1);
      } else if (has_ext(name, ".mp3")) {
        int f = open(path, O_RDONLY);
        if (f < 0) continue;
        long long sz = (long long)lseek(f, 0, SEEK_END);
        close(f);
        if (sz < 0) continue;
        snprintf(tracks[ntracks].path, PATH_MAX, "%s", path);
        tracks[ntracks].size = sz;
        sidecars(&tracks[ntracks]);
        ntracks++;
      }
    }
    if (ntracks >= MAX_TRACKS) break;
  }
  close(fd);
}

static void rescan(void) {
  ntracks = 0;
  dirs_visited = 0;
  scan_dir("/data/music", 0);
  scan_dir("/app0/music", 0);
  scan_dir("/mnt/usb0/music", 0);
  scan_dir("/mnt/ext0/music", 0);
  scan_dir("/mnt/ext1/music", 0);
}

static void folder_of(const char *path, char *out, size_t n) {
  /* parent directory basename, used as album/folder grouping */
  const char *slash = strrchr(path, '/');
  if (!slash || slash == path) { snprintf(out, n, "(root)"); return; }
  const char *prev = slash - 1;
  while (prev > path && *prev != '/') prev--;
  if (*prev == '/') prev++;
  size_t len = (size_t)(slash - prev);
  if (len >= n) len = n - 1;
  memcpy(out, prev, len);
  out[len] = 0;
  if (!strcmp(out, "music")) snprintf(out, n, "(music root)");
}

#define PLAYLISTS_PATH "/data/saber-music/playlists.json"
static void handle_playlists_get(int fd) {
  int f = open(PLAYLISTS_PATH, O_RDONLY);
  if (f < 0) {
    const char *b = "{\"playlists\":[]}";
    send_body(fd, "application/json", b, strlen(b));
    return;
  }
  sb_t s = {0};
  char buf[8192];
  long r;
  while ((r = read(f, buf, sizeof buf)) > 0) sb_put(&s, buf, (size_t)r);
  close(f);
  send_body(fd, "application/json", s.buf ? s.buf : "{\"playlists\":[]}",
            s.buf ? s.len : 16);
  free(s.buf);
}
static void handle_playlists_post(int fd, const char *body, size_t len) {
  mkdir("/data/saber-music", 0777);
  int f = open(PLAYLISTS_PATH, 0x0001 /* O_WRONLY */ | 0x0200 /* O_CREAT */ |
               0x0400 /* O_TRUNC */, 0666);
  if (f < 0) {
    const char *b = "{\"ok\":false,\"error\":\"cannot write /data/saber-music/playlists.json\"}";
    send_status(fd, 500, "application/json", (long long)strlen(b));
    send_all(fd, b, strlen(b));
    return;
  }
  size_t off = 0;
  while (off < len) {
    long w = write(f, body + off, len - off);
    if (w <= 0) break;
    off += (size_t)w;
  }
  close(f);
  const char *b = "{\"ok\":true}";
  send_body(fd, "application/json", b, strlen(b));
}

static void handle_request(int fd, const char *path, const char *range_hdr) {
  if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
    send_body(fd, "text/html; charset=utf-8", page_html, page_html_len);
  } else if (!strcmp(path, "/api/tracks") || !strcmp(path, "/api/rescan")) {
    if (!strcmp(path, "/api/rescan") || ntracks == 0) rescan();
    sb_t s = {0};
    sb_str(&s, "{\"tracks\":[");
    for (int i = 0; i < ntracks; i++) {
      const char *name = strrchr(tracks[i].path, '/');
      name = name ? name + 1 : tracks[i].path;
      char folder[256];
      folder_of(tracks[i].path, folder, sizeof folder);
      if (i) sb_str(&s, ",");
      sb_str(&s, "{\"name\":"); sb_json_str(&s, name);
      sb_str(&s, ",\"path\":"); sb_json_str(&s, tracks[i].path);
      sb_str(&s, ",\"folder\":"); sb_json_str(&s, folder);
      sb_fmt(&s, ",\"size\":%lld,\"hasCover\":%s,\"hasLyrics\":%s}",
             tracks[i].size, tracks[i].cover[0] ? "true" : "false",
             tracks[i].lyrics[0] ? "true" : "false");
    }
    sb_str(&s, "]}");
    send_body(fd, "application/json", s.buf ? s.buf : "{}", s.len);
    free(s.buf);
  } else if (!strcmp(path, "/api/playlists")) {
    handle_playlists_get(fd);
  } else if (!strncmp(path, "/track/", 7)) {
    int i = atoi(path + 7);
    if (i >= 0 && i < ntracks) serve_file(fd, tracks[i].path, range_hdr, "audio/mpeg");
    else send_404(fd);
  } else if (!strncmp(path, "/cover/", 7)) {
    int i = atoi(path + 7);
    if (i >= 0 && i < ntracks && tracks[i].cover[0])
      serve_file(fd, tracks[i].cover, NULL,
                 has_ext(tracks[i].cover, ".png") ? "image/png" : "image/jpeg");
    else send_404(fd);
  } else if (!strncmp(path, "/lyrics/", 8)) {
    int i = atoi(path + 8);
    if (i >= 0 && i < ntracks && tracks[i].lyrics[0])
      serve_file(fd, tracks[i].lyrics, NULL, "text/plain; charset=utf-8");
    else send_404(fd);
  } else {
    send_404(fd);
  }
}

/* case-insensitive substring search (strcasestr not in catalog) */
static const char *find_ci(const char *hay, const char *needle) {
  size_t nl = strlen(needle);
  for (; *hay; hay++) {
    size_t i = 0;
    while (i < nl && hay[i]) {
      char a = hay[i], b = needle[i];
      if (a >= 'A' && a <= 'Z') a += 32;
      if (b >= 'A' && b <= 'Z') b += 32;
      if (a != b) break;
      i++;
    }
    if (i == nl) return hay;
  }
  return NULL;
}

static void handle_conn(int fd) {
  static char req[262144];
  size_t used = 0;
  size_t header_end = 0;
  long content_length = 0;
  while (used < sizeof req - 1) {
    long r = recv(fd, req + used, sizeof req - 1 - used, 0);
    if (r <= 0) break;
    used += (size_t)r;
    req[used] = 0;
    if (!header_end) {
      const char *he = find_ci(req, "\r\n\r\n");
      if (he) {
        header_end = (size_t)(he - req) + 4;
        const char *cl = find_ci(req, "\r\nContent-Length:");
        if (cl) content_length = atoi(cl + 17);
      }
    }
    if (header_end && used >= header_end + (size_t)content_length) break;
    if (header_end && content_length == 0) break;
  }
  req[used] = 0;
  char method[16] = {0}, target[2048] = {0};
  if (sscanf(req, "%15s %2047s", method, target) == 2) {
    char *q = strchr(target, '?');
    if (q) *q = 0;
    if (strcmp(method, "GET") == 0) {
      char range[128] = {0};
      const char *rh = find_ci(req, "\r\nRange:");
      if (rh) sscanf(rh + 8, " %127[^\r\n]", range);
      handle_request(fd, target, range[0] ? range : NULL);
    } else if (strcmp(method, "POST") == 0 &&
               strcmp(target, "/api/playlists") == 0 && header_end) {
      size_t blen = used > header_end ? used - header_end : 0;
      if ((long)blen > content_length) blen = (size_t)content_length;
      handle_playlists_post(fd, req + header_end, blen);
    } else {
      send_404(fd);
    }
  } else {
    send_404(fd);
  }
  shutdown(fd, 2);
  close(fd);
}

int main(void) {
  int s = socket(2 /* AF_INET */, 1 /* SOCK_STREAM */, 0);
  if (s < 0) { notify("Saber Music: socket failed"); return 1; }
  struct {
    unsigned char len, family;
    unsigned short port;      /* network order */
    unsigned int addr;        /* INADDR_ANY */
    char zero[8];
  } addr;
  memset(&addr, 0, sizeof addr);
  addr.len = 16;
  addr.family = 2;
  addr.port = (unsigned short)((PORT << 8) | (PORT >> 8));
  if (bind(s, &addr, 16) != 0) {
    notify("Saber Music: port %d busy (already running?)", PORT);
    close(s);
    return 1;
  }
  if (listen(s, 16) != 0) { notify("Saber Music: listen failed"); close(s); return 1; }
  notify("Saber Music Player running: http://192.168.1.103:%d", PORT);
  for (;;) {
    int fd = accept(s, NULL, NULL);
    if (fd < 0) continue;
    handle_conn(fd);   /* iterative: one connection at a time, no threads */
  }
  return 0;
}
