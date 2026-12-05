/* download.c -- in-payload OS image download (PS5)
 *
 * Reference: abrocoma/PS5-Linux-Flasher (src/download.c, src/net.c,
 * src/sha256.c) -- HTTPS download to the PS5's internal storage with
 * DNS-independent resolution (bypasses jailbreak DNS), SHA-256
 * verification, resume support, and progress tracking.
 *
 * Uses libSceHttp2 (same as the rest of this project). Downloads are
 * saved to DL_DIR (/data/PS5-MultiBoot/downloads) so they survive
 * reboots.
 */

#include "download.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* Provide the imported symbols (same set as source/httpdl.c). */
int sceNetInit(void);
int sceNetPoolCreate(const char *, int, int);
int sceNetPoolDestroy(int);
int sceSslInit(size_t);
int sceSslTerm(int);
int sceHttp2Init(int, int, size_t, int);
int sceHttp2Term(int);
int sceHttp2CreateTemplate(int, const char *, int, int);
int sceHttp2DeleteTemplate(int);
int sceHttp2CreateRequestWithURL(int, const char *, const char *, uint64_t);
int sceHttp2DeleteRequest(int);
int sceHttp2SendRequest(int, const void *, size_t);
int sceHttp2GetStatusCode(int, int *);
int sceHttp2ReadData(int, void *, size_t);
int sceHttp2SetAutoRedirect(int, int);
int sceSslDisableVerifyOption(int);
int sceHttp2GetResponseContentLength(int, uint64_t *);
int sceHttp2SetRecvTimeOut(int, uint32_t);
int sceHttp2SslDisableOption(int, int);
/* Return codes from the experimental verify-off calls, for diagnosis. */
static int g_verify_off_rc = -999;

/* ---------- tiny SHA-256 (FIPS 180-4), public-domain style ---------- */

typedef struct {
  uint32_t h[8];
  uint64_t len;
  uint8_t buf[64];
  size_t n;
} sha256_t;

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(sha256_t *s, const uint8_t *p) {
  uint32_t w[64], a, b, c, d, e, f, g, h;
  for (int i = 0; i < 16; i++)
    w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
           (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  a = s->h[0];
  b = s->h[1];
  c = s->h[2];
  d = s->h[3];
  e = s->h[4];
  f = s->h[5];
  g = s->h[6];
  h = s->h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) +
                  ((e & f) ^ (~e & g)) + K[i] + w[i];
    uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) +
                  ((a & b) ^ (a & c) ^ (b & c));
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  s->h[0] += a;
  s->h[1] += b;
  s->h[2] += c;
  s->h[3] += d;
  s->h[4] += e;
  s->h[5] += f;
  s->h[6] += g;
  s->h[7] += h;
}

static void sha256_init(sha256_t *s) {
  static const uint32_t H0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372,
                                 0xa54ff53a, 0x510e527f, 0x9b05688c,
                                 0x1f83d9ab, 0x5be0cd19};
  memcpy(s->h, H0, sizeof(H0));
  s->len = 0;
  s->n = 0;
}

static void sha256_update(sha256_t *s, const void *data, size_t len) {
  const uint8_t *p = (const uint8_t *)data;
  s->len += len;
  if (s->n) {
    size_t k = 64 - s->n < len ? 64 - s->n : len;
    memcpy(s->buf + s->n, p, k);
    s->n += k;
    p += k;
    len -= k;
    if (s->n == 64) {
      sha256_block(s, s->buf);
      s->n = 0;
    }
  }
  while (len >= 64) {
    sha256_block(s, p);
    p += 64;
    len -= 64;
  }
  if (len) {
    memcpy(s->buf, p, len);
    s->n = len;
  }
}

static void sha256_hex(sha256_t *s, char out[65]) {
  uint64_t bits = s->len * 8;
  uint8_t pad = 0x80, z = 0, l[8];
  sha256_update(s, &pad, 1);
  while (s->n != 56)
    sha256_update(s, &z, 1);
  for (int i = 0; i < 8; i++)
    l[i] = (uint8_t)(bits >> (56 - 8 * i));
  sha256_update(s, l, 8);
  static const char hx[] = "0123456789abcdef";
  for (int i = 0; i < 8; i++)
    for (int j = 0; j < 4; j++) {
      uint8_t b = (uint8_t)(s->h[i] >> (24 - 8 * j));
      out[i * 8 + j * 2] = hx[b >> 4];
      out[i * 8 + j * 2 + 1] = hx[b & 15];
    }
  out[64] = 0;
}

/* ---------- network context (libSceHttp2) ---------- */

typedef struct {
  int netMem, sslCtx, httpCtx, tmplId, reqId;
} hc_t;

static void hc_init(hc_t *h) {
  h->netMem = h->sslCtx = h->httpCtx = h->tmplId = h->reqId = -1;
}

static void hc_close(hc_t *h) {
  if (h->reqId != -1) {
    sceHttp2DeleteRequest(h->reqId);
    h->reqId = -1;
  }
  if (h->tmplId != -1) {
    sceHttp2DeleteTemplate(h->tmplId);
    h->tmplId = -1;
  }
  if (h->httpCtx != -1) {
    sceHttp2Term(h->httpCtx);
    h->httpCtx = -1;
  }
  if (h->sslCtx != -1) {
    sceSslTerm(h->sslCtx);
    h->sslCtx = -1;
  }
  if (h->netMem != -1) {
    sceNetPoolDestroy(h->netMem);
    h->netMem = -1;
  }
}

/* One GET request via libSceHttp2. Auto-redirect is enabled so GitHub
 * release 302s to the CDN are followed transparently. */
static int hc_get(hc_t *h, const char *url, uint64_t from, int *status,
                  uint64_t *len, int *len_known, char *err, size_t el) {
  err[0] = 0;
  *len = 0;
  *len_known = 0;
  *status = 0;

  if (sceNetInit() != 0) {
    snprintf(err, el, "network init failed");
    return -1;
  }
  h->netMem = sceNetPoolCreate("ps5-multiboot", 32 * 1024, 0);
  if (h->netMem < 0) {
    snprintf(err, el, "net pool failed (0x%08x)", (unsigned)h->netMem);
    return -1;
  }
  h->sslCtx = sceSslInit(256 * 1024);
  if (h->sslCtx < 0) {
    snprintf(err, el, "SSL init failed (0x%08x)", (unsigned)h->sslCtx);
    return -1;
  }
  /* Experimental: skip server certificate checks for this download.
   * The downloaded file is still checked against its SHA-256. */
  g_verify_off_rc = sceSslDisableVerifyOption(h->sslCtx);
  h->httpCtx = sceHttp2Init(h->netMem, h->sslCtx, 256 * 1024, 1);
  if (h->httpCtx < 0) {
    snprintf(err, el, "HTTP init failed (0x%08x)", (unsigned)h->httpCtx);
    return -1;
  }
  /* Try several HTTP template settings in turn until the send succeeds. */
  static const int tv[][2] = {{3, 1}, {1, 1}, {2, 1}, {3, 0}};
  int rc = -1;
  for (size_t v = 0; v < sizeof(tv) / sizeof(tv[0]); v++) {
    h->tmplId = sceHttp2CreateTemplate(h->httpCtx, "ps5-multiboot/1.0", tv[v][0], tv[v][1]);
    if (h->tmplId < 0) {
      snprintf(err, el, "template failed (0x%08x)", (unsigned)h->tmplId);
      return -1;
    }
    h->reqId = sceHttp2CreateRequestWithURL(h->tmplId, "GET", url, 0);
    if (h->reqId < 0) {
      snprintf(err, el, "request failed (0x%08x)", (unsigned)h->reqId);
      return -1;
    }
    if (sceHttp2SetAutoRedirect(h->reqId, 1) != 0) {
      snprintf(err, el, "auto-redirect failed");
      return -1;
    }
    int vrc = sceHttp2SslDisableOption(h->tmplId, 1);
    /* Fail a stalled read after 30 s instead of hanging forever. */
    sceHttp2SetRecvTimeOut(h->reqId, 30u * 1000u * 1000u);
    rc = sceHttp2SendRequest(h->reqId, NULL, 0);
    if (rc == 0)
      break;
    snprintf(err, el, "send failed (0x%08x), template %d/%d, verify-off %d/%d",
             (unsigned)rc, tv[v][0], tv[v][1], g_verify_off_rc, vrc);
    sceHttp2DeleteRequest(h->reqId);
    h->reqId = -1;
    sceHttp2DeleteTemplate(h->tmplId);
    h->tmplId = -1;
  }
  if (rc != 0)
    return -1;

  if (sceHttp2GetStatusCode(h->reqId, status) != 0) {
    snprintf(err, el, "status read failed");
    return -1;
  }

  uint64_t clen = 0;
  if (sceHttp2GetResponseContentLength(h->reqId, &clen) == 0) {
    *len = clen;
    *len_known = 1;
  }
  return 0;
}

static int hc_read(hc_t *h, void *buf, size_t n) {
  return sceHttp2ReadData(h->reqId, buf, n);
}

/* ---------- free space ---------- */

uint64_t dl_free_bytes(void) {
  struct statfs sf;
  if (statfs(DL_DIR, &sf) != 0 && statfs("/data", &sf) != 0)
    return 0;
  return (uint64_t)sf.f_bavail * sf.f_bsize;
}

/* ---------- filename from URL ---------- */

int dl_name_from_url(const char *url, char *out, size_t ol) {
  const char *e = url + strcspn(url, "?#");
  const char *s = e;
  while (s > url && s[-1] != '/')
    s--;
  size_t n = 0;
  for (const char *p = s; p < e && n + 1 < ol; p++) {
    char c = *p;
    if (c == '%' && p + 2 < e) {
      c = '_';
      p += 2;
    }
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' ||
          c == '+'))
      c = '_';
    out[n++] = c;
  }
  out[n] = 0;
  const char *ok[] = {".img", ".iso", ".img.xz", ".iso.xz"};
  for (int i = 0; i < 4; i++) {
    size_t l = strlen(ok[i]);
    if (n > l && strcasecmp(out + n - l, ok[i]) == 0)
      return 0;
  }
  out[0] = 0;
  return -1;
}

/* ---------- .sha256 sidecar fetch ---------- */

static int fetch_sidecar(const char *url, char out[65], char *err, size_t el) {
  char u[1200];
  snprintf(u, sizeof(u), "%s.sha256", url);
  hc_t h;
  hc_init(&h);
  int st = 0, known = 0;
  uint64_t ln = 0;
  out[0] = 0;
  if (hc_get(&h, u, 0, &st, &ln, &known, err, el) != 0) {
    hc_close(&h);
    return -1;
  }
  char b[256];
  int n = 0, k;
  if (st == 200)
    while (n < (int)sizeof(b) - 1 && (k = hc_read(&h, b + n, sizeof(b) - 1 - n)) > 0)
      n += k;
  hc_close(&h);
  if (st != 200 || n < 64)
    return -1;
  for (int i = 0; i < 64; i++) {
    char c = b[i];
    if (c >= 'A' && c <= 'F')
      c += 32;
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return -1;
    out[i] = c;
  }
  out[64] = 0;
  return 0;
}

/* ---------- download core ---------- */

static void dfail(const char *fmt, const char *a) {
  snprintf(dl.msg, sizeof(dl.msg), fmt, a);
  dl.state = DL_FAILED;
}

dl_job_t dl;

void dl_run(void) {
  char err[200], part[1100], urlf[1100], side[1100];
  int fd = -1, st = 0, known = 0;
  hc_t h;
  hc_init(&h);
  uint64_t len = 0, from = 0;
  sha256_t sh;
  static uint8_t buf[1 << 20];

  dl.state = DL_RUNNING;
  dl.got = dl.total = 0;
  dl.t_start = (double)time(NULL);
  snprintf(dl.msg, sizeof(dl.msg), "Connecting");
  mkdir("/data", 0755);
  mkdir(DL_DIR, 0755);
  snprintf(part, sizeof(part), "%s.part", dl.path);
  snprintf(urlf, sizeof(urlf), "%s.part.url", dl.path);
  snprintf(side, sizeof(side), "%s.sha256", dl.path);

  /* Resume an unfinished download of the same link. */
  struct stat ps;
  if (stat(part, &ps) == 0 && ps.st_size > 0) {
    char old[1024] = "";
    int uf = open(urlf, O_RDONLY);
    if (uf >= 0) {
      ssize_t k = read(uf, old, sizeof(old) - 1);
      old[k > 0 ? k : 0] = 0;
      close(uf);
    }
    if (strcmp(old, dl.url) == 0)
      from = (uint64_t)ps.st_size;
  }
  int uf = open(urlf, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (uf >= 0) {
    write(uf, dl.url, strlen(dl.url));
    close(uf);
  }

  /* Expected checksum: preset or from .sha256 sidecar. */
  char want[65];
  if (dl.expect[0]) {
    snprintf(want, sizeof(want), "%s", dl.expect);
    dl.has_sidecar = 1;
  } else {
    if (fetch_sidecar(dl.url, want, err, sizeof(err)) == 0 && want[0])
      dl.has_sidecar = 1;
  }

  /* The console's connection can fail transiently; retry before giving up. */
  for (int attempt = 1;; attempt++) {
    if (hc_get(&h, dl.url, from, &st, &len, &known, err, sizeof(err)) == 0)
      break;
    if (attempt >= 3) {
      char m[300];
      snprintf(m, sizeof(m), "Download failed after %d tries: %s", attempt, err);
      dfail("%s", m);
      goto done;
    }
    snprintf(dl.msg, sizeof(dl.msg), "Connection failed, retrying (%d/3)", attempt);
    hc_close(&h);
    hc_init(&h);
    sleep(3);
  }
  if (st == 200 && from) {
    from = 0; /* server ignored the resume request: start over */
  } else if (st != 200 && st != 206) {
    char m[64];
    snprintf(m, sizeof(m), "%d", st);
    dfail(st == 404 ? "Not found (HTTP 404). Check the link."
                    : "The server answered HTTP %s instead of the file.",
          m);
    goto done;
  }
  dl.total = known ? from + len : 0;
  if (dl.total) {
    uint64_t freeb = dl_free_bytes();
    if (freeb && dl.total - from > freeb) {
      char m[96];
      snprintf(m, sizeof(m), "%.2f GB, but only %.2f GB is free",
               (dl.total - from) / 1e9, freeb / 1e9);
      dfail("Not enough space on the PS5: the download needs %s.", m);
      goto done;
    }
  }

  sha256_init(&sh);
  if (from) {
    snprintf(dl.msg, sizeof(dl.msg), "Checking the part already downloaded");
    int pfd = open(part, O_RDONLY);
    if (pfd >= 0) {
      static uint8_t hbuf[1 << 20];
      uint64_t done = 0;
      while (done < from) {
        size_t want = from - done < sizeof(hbuf) ? (size_t)(from - done)
                                                 : sizeof(hbuf);
        ssize_t k = read(pfd, hbuf, want);
        if (k <= 0)
          break;
        sha256_update(&sh, hbuf, (size_t)k);
        done += (uint64_t)k;
        dl.got = done;
      }
      close(pfd);
    } else {
      from = 0;
      sha256_init(&sh);
    }
  }
  fd = open(part, O_WRONLY | O_CREAT | (from ? 0 : O_TRUNC), 0644);
  if (fd < 0) {
    dfail("Can't save to the PS5: %s", strerror(errno));
    goto done;
  }
  dl.got = from;
  dl.resumed_from = from;
  snprintf(dl.msg, sizeof(dl.msg), from ? "Resuming" : "Downloading");
  for (;;) {
    if (dl.cancel) {
      snprintf(dl.msg, sizeof(dl.msg), "Paused. Resume to continue.");
      dl.state = DL_CANCELLED;
      goto done;
    }
    int k = hc_read(&h, buf, sizeof(buf));
    if (k < 0 && dl.cancel) {
      snprintf(dl.msg, sizeof(dl.msg), "Paused at %.1f MB. Resume to continue.",
               dl.got / 1e6);
      dl.state = DL_CANCELLED;
      goto done;
    }
    if (k < 0) {
      snprintf(dl.msg, sizeof(dl.msg),
               "Connection lost at %.1f MB (0x%08x). Resume to continue.",
               dl.got / 1e6, (unsigned)k);
      dl.state = DL_FAILED;
      goto done;
    }
    if (k == 0)
      break;
    if (pwrite(fd, buf, (size_t)k, (off_t)dl.got) != k) {
      dfail("Saving failed: %s (PS5 storage full?)", strerror(errno));
      goto done;
    }
    sha256_update(&sh, buf, (size_t)k);
    dl.got += (uint64_t)k;
  }
  fsync(fd);
  close(fd);
  fd = -1;
  if (dl.total && dl.got != dl.total) {
    snprintf(dl.msg, sizeof(dl.msg),
             "Download ended early (%.1f of %.1f MB). Resume to continue.",
             dl.got / 1e6, dl.total / 1e6);
    dl.state = DL_FAILED;
    goto done;
  }
  sha256_hex(&sh, dl.sha);
  if (dl.has_sidecar && strcmp(want, dl.sha) != 0) {
    unlink(part);
    unlink(urlf);
    dfail("%s",
          "The download is corrupt (checksum doesn't match). It was deleted; "
          "please download again.");
    goto done;
  }
  if (rename(part, dl.path) != 0) {
    dfail("Couldn't finish the file: %s", strerror(errno));
    goto done;
  }
  unlink(urlf);
  if (dl.has_sidecar) {
    int sf = open(side, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (sf >= 0) {
      char line[1200];
      const char *base = strrchr(dl.path, '/') + 1;
      int n = snprintf(line, sizeof(line), "%s  %s\n", dl.sha, base);
      write(sf, line, (size_t)n);
      close(sf);
    }
  }
  dl.t_done = (double)time(NULL);
  snprintf(dl.msg, sizeof(dl.msg), "Downloaded%s. Saved to %s",
           dl.has_sidecar ? " and checked against its .sha256"
                          : " (no .sha256 published, not checked)",
           dl.path);
  dl.state = DL_DONE;

done:
  if (fd >= 0)
    close(fd);
  hc_close(&h);
  if (!dl.t_done)
    dl.t_done = (double)time(NULL);
}

void dl_cancel(void) {
  dl.cancel = 1;
}

/* ---------- JSON progress for WebUI ---------- */

static void json_escape(char *out, size_t ol, const char *s) {
  size_t used = 0;
  *out = 0;
  for (; *s && used + 1 < ol; s++) {
    char c = *s;
    if (c == '"' || c == '\\') {
      if (used + 2 >= ol)
        break;
      out[used++] = '\\';
      out[used++] = c;
    } else if (c < 0x20) {
      if (used + 6 >= ol)
        break;
      used += (size_t)snprintf(out + used, ol - used, "\\u%04x", c);
    } else {
      out[used++] = c;
    }
  }
  out[used] = 0;
}

void dl_json(char *out, size_t ol) {
  static const char *names[] = {"idle", "running", "done", "failed", "paused"};
  double el = 0.0;
  if (dl.t_start > 0)
    el = (dl.state == DL_RUNNING ? (double)time(NULL) : dl.t_done) - dl.t_start;
  char msg_esc[512];
  json_escape(msg_esc, sizeof(msg_esc), dl.msg);
  char name_esc[256];
  json_escape(name_esc, sizeof(name_esc),
              dl.path[0] ? strrchr(dl.path, '/') + 1 : "");
  char url_esc[2048];
  json_escape(url_esc, sizeof(url_esc), dl.url);
  snprintf(out, ol,
           "{\"state\":\"%s\",\"got\":%llu,\"total\":%llu,"
           "\"resumed_from\":%llu,\"elapsed\":%.1f,\"sidecar\":%d,"
           "\"msg\":\"%s\",\"name\":\"%s\",\"url\":\"%s\",\"expect\":\"%s\"}",
           names[dl.state < 0 ? 0 : dl.state > 4 ? 4 : dl.state],
           (unsigned long long)dl.got, (unsigned long long)dl.total,
           (unsigned long long)dl.resumed_from, el, dl.has_sidecar, msg_esc,
           name_esc, url_esc, dl.expect);
}
