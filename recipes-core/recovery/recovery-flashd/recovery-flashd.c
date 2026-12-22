// SPDX-License-Identifier: MIT
/*
 * recovery-flashd - receive an image over the adb protocol (TCP) and write it to flash.
 *
 * The PC side is the stock tool:  adb connect ADDR:5555 ; adb sideload FILE
 *
 *   main thread   poll() loop: adb packets, asks the PC for blocks, fills the ring buffer
 *   job thread    reads the ring, recognises the format by content, writes, reads back
 *
 * All parsing of the file is plain blocking code in the job thread. Everything it knows about the
 * network is ring_read(), which fails as soon as the transfer is aborted.
 *
 * There is no authentication here: access is protected by the WPA2 key of the access point, so
 * listen on the address of that access point only.
 */
#define _GNU_SOURCE
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <linux/fs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "sha256.h"

_Static_assert(sizeof(off_t) == 8, "64-bit file offsets are required");

#define MIB (1024u * 1024u)
#define ALIGN 4096u /* for O_DIRECT */
#define MIN(a, b) ((a) < (b) ? (a) : (b))

/* Exit codes. The caller does the reboot, so that it can stop the screen and sync first. */
enum { EXIT_OK = 0, EXIT_FATAL = 1, EXIT_USAGE = 2,
       EXIT_REBOOT = 10, EXIT_REBOOT_BOOTLOADER = 11, EXIT_REBOOT_RECOVERY = 12 };

struct target {
    const char *path; /* NULL: not configured, never written */
    uint64_t size;
    int fd;
};

static struct {
    struct target boot, userdata;
    bool allow_files;       /* tests: targets may be regular files */
    size_t buffer;          /* ring buffer, power of two */
    unsigned timeout_ms;    /* the PC stops sending */
    uint32_t adb_version;
    const char *name, *model, *device;
} cfg = {
    .boot = { .fd = -1 }, .userdata = { .fd = -1 },
    .buffer = 64 * MIB, .timeout_ms = 30000, .adb_version = 0x01000001,
    .name = "asteroid", .model = "AsteroidOS_Recovery", .device = "watch",
};

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

__attribute__((format(printf, 1, 2))) static void logf_(const char *fmt, ...)
{
    char line[512];
    uint64_t t = now_ms();
    int n = snprintf(line, sizeof(line), "[%" PRIu64 ".%03u] ", t / 1000, (unsigned)(t % 1000));
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
    va_end(ap);
    fprintf(stderr, "%s\n", line);
}

static uint32_t le16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }
static void put_le32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static bool all_zero(const uint8_t *p, size_t n)
{
    while (n--)
        if (*p++)
            return false;
    return true;
}

/* ---- Events for the screen program (stdout) ----------------------------------------------- */

static struct {
    pthread_mutex_t mu;
    char state[16];
    char status[25];
    int pct[2], sent[2]; /* download, write */
    uint64_t pct_ms, error_ms;
} ev = { .mu = PTHREAD_MUTEX_INITIALIZER, .sent = { -1, -1 }, .pct = { -1, -1 } };

/* A screen program that died or hangs must never stop the flashing: drop the line instead. */
static void ev_line(const char *key, const char *value)
{
    char line[64];
    struct pollfd p = { .fd = STDOUT_FILENO, .events = POLLOUT };
    int n = snprintf(line, sizeof(line), "%s %s\n", key, value);
    if (poll(&p, 1, 0) == 1 && (p.revents & POLLOUT) && write(STDOUT_FILENO, line, (size_t)n) < 0)
        return;
}

static void ev_flush_pct(void)
{
    static const char *const key[2] = { "download", "write" };
    for (int i = 0; i < 2; i++) {
        char num[12];
        if (ev.pct[i] == ev.sent[i])
            continue;
        ev.sent[i] = ev.pct[i];
        snprintf(num, sizeof(num), "%d", ev.pct[i]);
        ev_line(key[i], num);
    }
    ev.pct_ms = now_ms();
}

/* Sends the state and the text together; percentages go first, so "write 100" precedes "verify". */
static void ev_state(const char *state, const char *status)
{
    pthread_mutex_lock(&ev.mu);
    ev_flush_pct();
    if (strcmp(ev.state, state)) {
        snprintf(ev.state, sizeof(ev.state), "%s", state);
        ev_line("state", state);
    }
    if (strcmp(ev.status, status)) {
        snprintf(ev.status, sizeof(ev.status), "%.24s", status);
        ev_line("status", ev.status);
    }
    if (!strcmp(state, "error"))
        ev.error_ms = now_ms();
    pthread_mutex_unlock(&ev.mu);
}

enum { EV_DOWNLOAD, EV_WRITE };

/* Progress only moves forward; ev_tick() sends it a few times a second. */
static void ev_percent(int which, uint64_t part, uint64_t whole)
{
    int pct = whole ? (int)(part >= whole ? 100 : part / (whole / 100 + 1)) : 0;
    pthread_mutex_lock(&ev.mu);
    if (pct > ev.pct[which])
        ev.pct[which] = pct;
    pthread_mutex_unlock(&ev.mu);
}

static void ev_begin(void)
{
    ev_state("busy", "Receiving");
    pthread_mutex_lock(&ev.mu);
    ev.pct[0] = ev.pct[1] = 0;
    ev.sent[0] = ev.sent[1] = -1;
    ev_flush_pct();
    pthread_mutex_unlock(&ev.mu);
}

/* Called from the main loop. A result stays on the screen: "done" until the next transfer, "error"
 * for at least five seconds, because the PC reconnects by itself at once after a broken one. */
static void ev_tick(bool session, bool connected)
{
    bool idle_state;
    pthread_mutex_lock(&ev.mu);
    if (now_ms() - ev.pct_ms >= 250)
        ev_flush_pct();
    idle_state = !session && strcmp(ev.state, "done") &&
                 !(!strcmp(ev.state, "error") && now_ms() - ev.error_ms < 5000);
    if (!strcmp(ev.state, "error") && !connected)
        idle_state = false; /* nothing new to say: keep the reason visible */
    pthread_mutex_unlock(&ev.mu);
    if (idle_state)
        ev_state(connected ? "connected" : "idle", connected ? "PC connected" : "Waiting for PC");
}

/* ---- Ring buffer between the network and the job ------------------------------------------- */

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t *buf;
    size_t cap;            /* power of two */
    uint64_t in, out;      /* bytes ever put in / taken out */
    uint64_t total;        /* size of the file */
    const char *abort;     /* reason, set by the main thread */
    bool want_space;       /* main thread waits for free space */
    bool finished;         /* job thread is through */
} ring = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static int wake_fd = -1; /* eventfd: job thread or signal handler -> main loop */

static void wake_main(void)
{
    uint64_t one = 1;
    if (wake_fd >= 0 && write(wake_fd, &one, sizeof(one)) < 0)
        return; /* counter full: the loop wakes up anyway */
}

/* Main thread; the caller has made sure that n bytes are free. */
static void ring_write(const uint8_t *p, size_t n)
{
    size_t at = (size_t)(ring.in & (ring.cap - 1)); /* only this thread changes .in */
    size_t first = MIN(n, ring.cap - at);
    memcpy(ring.buf + at, p, first);
    memcpy(ring.buf, p + first, n - first);
    pthread_mutex_lock(&ring.mu);
    ring.in += n;
    pthread_cond_signal(&ring.cv);
    pthread_mutex_unlock(&ring.mu);
}

static const char *ring_aborted(void)
{
    pthread_mutex_lock(&ring.mu);
    const char *why = ring.abort;
    pthread_mutex_unlock(&ring.mu);
    return why;
}

/* Job thread: at least one byte, 0 at the end of the file, -1 if the transfer was aborted. */
static ssize_t ring_read(uint8_t *p, size_t n)
{
    bool wake;
    pthread_mutex_lock(&ring.mu);
    while (ring.in == ring.out && ring.out < ring.total && !ring.abort)
        pthread_cond_wait(&ring.cv, &ring.mu);
    if (ring.abort || ring.out == ring.total) {
        bool aborted = ring.abort != NULL;
        pthread_mutex_unlock(&ring.mu);
        return aborted ? -1 : 0;
    }
    uint64_t have = ring.in - ring.out;
    size_t at = (size_t)(ring.out & (ring.cap - 1));
    pthread_mutex_unlock(&ring.mu); /* the bytes stay ours until .out moves */
    n = (size_t)MIN((uint64_t)n, have);
    n = MIN(n, ring.cap - at);
    memcpy(p, ring.buf + at, n);
    pthread_mutex_lock(&ring.mu);
    ring.out += n;
    wake = ring.want_space;
    ring.want_space = false;
    pthread_mutex_unlock(&ring.mu);
    if (wake)
        wake_main();
    return (ssize_t)n;
}

/* ---- Job: error reporting ------------------------------------------------------------------ */

static char job_error[25]; /* first error of the running job, text for the screen */

/* Records the first error (later ones are consequences) and returns -1. */
__attribute__((format(printf, 2, 3))) static int fail(const char *status, const char *fmt, ...)
{
    char detail[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    logf_("error: %s: %s", status, detail);
    if (!job_error[0])
        snprintf(job_error, sizeof(job_error), "%.24s", status);
    return -1;
}

/* ---- Job: input layers  (ring -> [gunzip] -> [tar member] -> [gunzip]) ----------------------- */

#define UNKNOWN_SIZE UINT64_MAX
#define PEEK 4096u

struct src {
    ssize_t (*fill)(struct src *, uint8_t *, size_t); /* >0 bytes, 0 end, -1 error */
    struct src *parent;
    uint64_t remain;      /* bytes the consumer can still get, or UNKNOWN_SIZE */
    uint8_t peek[PEEK];   /* read ahead to recognise the format */
    size_t peek_pos, peek_len;
    uint64_t left;        /* tar member: not yet taken from the archive */
    struct sha256 sha;    /* tar member: over the bytes as they are in the archive */
    z_stream z;           /* gunzip */
    uint8_t *zin;
    bool zeof, zend;
};

static ssize_t src_read(struct src *s, uint8_t *p, size_t n)
{
    ssize_t r;
    if (!n)
        return 0;
    if (s->peek_pos < s->peek_len) {
        r = (ssize_t)MIN(n, s->peek_len - s->peek_pos);
        memcpy(p, s->peek + s->peek_pos, (size_t)r);
        s->peek_pos += (size_t)r;
    } else {
        r = s->fill(s, p, n);
    }
    if (r > 0 && s->remain != UNKNOWN_SIZE)
        s->remain -= (uint64_t)r;
    return r;
}

/* Fewer than n bytes only at the end of the input. */
static ssize_t src_read_full(struct src *s, uint8_t *p, size_t n)
{
    size_t got = 0;
    while (got < n) {
        ssize_t r = src_read(s, p + got, n - got);
        if (r < 0)
            return -1;
        if (!r)
            break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static int src_need(struct src *s, uint8_t *p, size_t n)
{
    ssize_t r = src_read_full(s, p, n);
    if (r < 0)
        return -1;
    return (size_t)r == n ? 0 : fail("File incomplete", "input ends in the middle of a structure");
}

static int src_expect_end(struct src *s)
{
    uint8_t b;
    ssize_t r = src_read(s, &b, 1);
    return r > 0 ? fail("Damaged file", "unexpected data after the image") : (int)r;
}

static ssize_t fill_ring(struct src *s, uint8_t *p, size_t n)
{
    (void)s;
    ssize_t r = ring_read(p, n);
    return r < 0 ? fail(ring_aborted(), "transfer aborted") : r;
}

static ssize_t fill_member(struct src *s, uint8_t *p, size_t n)
{
    if (!s->left)
        return 0;
    ssize_t r = src_read(s->parent, p, (size_t)MIN((uint64_t)n, s->left));
    if (!r)
        return fail("File incomplete", "archive ends inside a member");
    if (r > 0) {
        s->left -= (uint64_t)r;
        sha256_update(&s->sha, p, (size_t)r);
    }
    return r;
}

static ssize_t fill_gunzip(struct src *s, uint8_t *p, size_t n)
{
    n = MIN(n, MIB);
    for (;;) {
        if (!s->z.avail_in && !s->zeof) {
            ssize_t r = src_read(s->parent, s->zin, 65536);
            if (r < 0)
                return -1;
            s->zeof = !r;
            s->z.next_in = s->zin;
            s->z.avail_in = (uInt)r;
        }
        if (s->zend)
            return s->z.avail_in ? fail("Damaged file", "data after the gzip stream") : 0;
        s->z.next_out = p;
        s->z.avail_out = (uInt)n;
        int z = inflate(&s->z, Z_NO_FLUSH);
        size_t made = n - s->z.avail_out;
        if (z == Z_STREAM_END)
            s->zend = true;
        else if (z != Z_OK && z != Z_BUF_ERROR)
            return fail("Damaged file", "gzip: %s", s->z.msg ? s->z.msg : "error");
        if (made)
            return (ssize_t)made;
        if (s->zeof && !s->zend)
            return fail("File incomplete", "gzip stream ends too early");
    }
}

static int gunzip_open(struct src *s, struct src *parent)
{
    memset(s, 0, sizeof(*s));
    s->fill = fill_gunzip;
    s->parent = parent;
    s->remain = UNKNOWN_SIZE;
    s->zin = malloc(65536);
    if (!s->zin || inflateInit2(&s->z, 15 + 16) != Z_OK) {
        free(s->zin);
        s->zin = NULL;
        return fail("Out of memory", "gzip decoder");
    }
    return 0;
}

static void gunzip_close(struct src *s)
{
    if (s->zin)
        inflateEnd(&s->z);
    free(s->zin);
    s->zin = NULL;
}

enum kind { K_ERROR = -1, K_UNKNOWN, K_BOOT, K_EXT4, K_SPARSE, K_TAR, K_GZIP };
static const char *const kind_name[] = { "unknown", "boot image", "ext4", "sparse", "tar", "gzip" };

/* Octal; UINT64_MAX if it makes no sense. That includes the binary form for files over 8 GB. */
static uint64_t tar_number(const uint8_t *p, int n)
{
    uint64_t v = 0;
    int i = 0;
    while (i < n && p[i] == ' ')
        i++;
    if (i == n || p[i] < '0' || p[i] > '7')
        return UINT64_MAX;
    for (; i < n && p[i] >= '0' && p[i] <= '7'; i++) /* 12 digits at most: no overflow */
        v = v * 8 + (uint64_t)(p[i] - '0');
    return i == n || p[i] == 0 || p[i] == ' ' ? v : UINT64_MAX;
}

static bool tar_checksum_ok(const uint8_t *h)
{
    uint64_t sum = 0;
    for (int i = 0; i < 512; i++)
        sum += i >= 148 && i < 156 ? ' ' : h[i];
    return sum == tar_number(h + 148, 8);
}

static enum kind src_detect(struct src *s)
{
    if (!s->peek_len) {
        while (s->peek_len < PEEK) {
            ssize_t r = s->fill(s, s->peek + s->peek_len, PEEK - s->peek_len);
            if (r < 0)
                return K_ERROR;
            if (!r)
                break;
            s->peek_len += (size_t)r;
        }
    }
    const uint8_t *p = s->peek;
    size_t n = s->peek_len;
    if (n >= 8 && !memcmp(p, "ANDROID!", 8))
        return K_BOOT;
    if (n >= 4 && le32(p) == 0xed26ff3a)
        return K_SPARSE;
    if (n >= 3 && p[0] == 0x1f && p[1] == 0x8b && p[2] == 8)
        return K_GZIP;
    if (n >= 512 && !memcmp(p + 257, "ustar", 5) && tar_checksum_ok(p))
        return K_TAR;
    if (n >= 0x43a && le16(p + 0x438) == 0xef53)
        return K_EXT4;
    return K_UNKNOWN;
}

/* ---- Job: targets --------------------------------------------------------------------------- */

/* Any mount of the device counts, also one made through another device node. */
static bool dev_is_mounted(FILE *mountinfo, unsigned maj, unsigned min)
{
    char line[4096];
    bool start = true, found = false;
    while (!found && fgets(line, sizeof(line), mountinfo)) {
        unsigned a, b;
        if (start && sscanf(line, "%*u %*u %u:%u ", &a, &b) == 2 && a == maj && b == min)
            found = true;
        start = strchr(line, '\n') != NULL; /* ignore the rest of an overlong line */
    }
    return found;
}

static int target_open(struct target *t)
{
    struct stat st;
    if (t->fd >= 0)
        return 0;
    if (!t->path)
        return fail("No target for this", "no target configured for this kind of image");
    if (stat(t->path, &st))
        return fail("Target not found", "%s: %s", t->path, strerror(errno));
    if (S_ISBLK(st.st_mode)) {
        FILE *f = fopen("/proc/self/mountinfo", "re");
        bool busy = !f || dev_is_mounted(f, major(st.st_rdev), minor(st.st_rdev));
        if (f)
            fclose(f);
        if (busy)
            return fail("Target in use", "%s is mounted", t->path);
    } else if (!S_ISREG(st.st_mode) || !cfg.allow_files) {
        return fail("Target not found", "%s is not a block device", t->path);
    }
    /* O_EXCL without O_CREAT: the kernel refuses a block device that is mounted, swap or mapped,
     * and nobody can mount it while we write. */
    int fd = open(t->path, O_RDWR | O_CLOEXEC | (S_ISBLK(st.st_mode) ? O_EXCL : 0));
    if (fd < 0)
        return fail(errno == EBUSY ? "Target in use" : "Cannot open target", "%s: %s", t->path,
                    strerror(errno));
    t->size = (uint64_t)st.st_size;
    if (S_ISBLK(st.st_mode) && ioctl(fd, BLKGETSIZE64, &t->size)) {
        int e = errno;
        close(fd);
        return fail("Cannot open target", "%s: size: %s", t->path, strerror(e));
    }
    t->fd = fd;
    logf_("target %s: %" PRIu64 " bytes", t->path, t->size);
    return 0;
}

static void target_close(struct target *t)
{
    if (t->fd >= 0)
        close(t->fd);
    t->fd = -1;
}

static int target_write(struct target *t, const uint8_t *p, size_t n, uint64_t at)
{
    if (at > t->size || n > t->size - at) /* last line of defence, callers check earlier */
        return fail("Image too big", "%s: write past the end", t->path);
#ifdef FLASHD_TEST_HOOKS
    if (getenv("FLASHD_SLOW_MS")) /* a slow flash */
        usleep((useconds_t)atoi(getenv("FLASHD_SLOW_MS")) * 1000);
#endif
    while (n) {
        ssize_t r = pwrite(t->fd, p, n, (off_t)at);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return fail("Write error", "%s at %" PRIu64 ": %s", t->path, at,
                        r ? strerror(errno) : "no progress");
        p += r;
        n -= (size_t)r;
        at += (uint64_t)r;
    }
    return 0;
}

static int target_sync(struct target *t)
{
    return fsync(t->fd) ? fail("Write error", "%s: fsync: %s", t->path, strerror(errno)) : 0;
}

#ifdef FLASHD_TEST_HOOKS
/* FLASHD_CORRUPT=PATH:OFFSET:COUNT flips a byte behind our back before the next COUNT read-backs. */
static void test_corrupt(struct target *t)
{
    static int left = -1;
    static char path[256];
    static unsigned long off;
    const char *e = getenv("FLASHD_CORRUPT");
    uint8_t b;
    if (e && left < 0 && sscanf(e, "%255[^:]:%lu:%d", path, &off, &left) != 3)
        abort();
    if (!e || left <= 0 || strcmp(path, t->path))
        return;
    left--;
    if (pread(t->fd, &b, 1, (off_t)off) == 1) {
        b ^= 0x10;
        if (pwrite(t->fd, &b, 1, (off_t)off) == 1 && !fsync(t->fd))
            logf_("test hook: corrupted %s at %lu", path, off);
    }
}
#endif

/* Reads len bytes back from the medium, not from the page cache, and compares the SHA-256. */
static int target_verify(struct target *t, uint64_t len, const uint8_t want[32], bool abortable)
{
    struct sha256 sha;
    uint8_t got[32], *buf = NULL;
    uint64_t t0 = now_ms(), done = 0;
    int ret = -1, flags;
#ifdef FLASHD_TEST_HOOKS
    test_corrupt(t);
#endif
    ioctl(t->fd, BLKFLSBUF, 0); /* fails on files, harmless */
    posix_fadvise(t->fd, 0, 0, POSIX_FADV_DONTNEED);
    int fd = open(t->path, O_RDONLY | O_CLOEXEC | O_DIRECT);
    if (fd < 0)
        fd = open(t->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || posix_memalign((void **)&buf, ALIGN, MIB)) {
        fail("Read error", "%s: cannot read back", t->path);
        goto out;
    }
    sha256_init(&sha);
    while (done < len) {
        const char *why = abortable ? ring_aborted() : NULL;
        if (why) {
            fail(why, "aborted while reading back");
            goto out;
        }
        /* Always a full aligned megabyte: O_DIRECT needs it, the end of the target cuts it. */
        ssize_t r = pread(fd, buf, MIB, (off_t)done);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && errno == EINVAL && (flags = fcntl(fd, F_GETFL)) >= 0 && (flags & O_DIRECT)) {
            fcntl(fd, F_SETFL, flags & ~O_DIRECT);
            continue;
        }
        if (r <= 0 || (r < (ssize_t)MIB && done + (uint64_t)r < len)) {
            fail("Read error", "%s at %" PRIu64 ": %s", t->path, done,
                 r < 0 ? strerror(errno) : "short read");
            goto out;
        }
        size_t n = (size_t)MIN((uint64_t)r, len - done);
        sha256_update(&sha, buf, n);
        done += n;
    }
    sha256_final(&sha, got);
    if (memcmp(got, want, 32)) {
        logf_("%s: read-back differs from what was sent", t->path);
        ret = 1;
        goto out;
    }
    logf_("%s: %" PRIu64 " bytes read back and correct, %" PRIu64 " ms", t->path, len, now_ms() - t0);
    ret = 0;
out:
    if (fd >= 0)
        close(fd);
    free(buf);
    return ret; /* 0 same, 1 different, -1 error */
}

/* ---- Job: root file system -> userdata ------------------------------------------------------- */

/*
 * The first megabyte (with the superblock) is wiped before anything else is written and gets its
 * content last, after all checks that are possible before the read-back. So an interrupted or
 * failed update never looks like a file system: the state is clear, and flashing again repairs it.
 */
struct fsout {
    struct target *t;
    uint8_t *buf, *head; /* one MiB each */
    size_t fill, head_len;
    uint64_t pos;        /* bytes handed on from buf */
    uint64_t synced;
    uint64_t total;      /* expected size of the image, or UNKNOWN_SIZE */
    uint64_t fs_size;    /* from the superblock */
    struct sha256 sha;
    bool dirty;          /* the old content is gone */
};

static int fsout_open(struct fsout *o, uint64_t total)
{
    memset(o, 0, sizeof(*o));
    o->t = &cfg.userdata;
    o->total = total;
    sha256_init(&o->sha);
    if (target_open(o->t))
        return -1;
    if (total != UNKNOWN_SIZE && total > o->t->size)
        return fail("Image too big", "%" PRIu64 " bytes for a target of %" PRIu64, total, o->t->size);
    if (posix_memalign((void **)&o->buf, ALIGN, MIB) || posix_memalign((void **)&o->head, ALIGN, MIB))
        return fail("Out of memory", "write buffers");
    return 0;
}

static int fsout_wipe_head(struct fsout *o)
{
    static const uint8_t zero[65536];
    for (size_t at = 0; at < o->head_len; at += sizeof(zero))
        if (target_write(o->t, zero, MIN(sizeof(zero), o->head_len - at), at))
            return -1;
    return target_sync(o->t);
}

static int ext4_check(struct fsout *o, const uint8_t *p, size_t n)
{
    const uint8_t *sb = p + 0x400;
    if (n < 0x800 || le16(sb + 0x38) != 0xef53)
        return fail("Wrong image", "no ext4 file system inside");
    uint32_t log = le32(sb + 0x18), incompat = le32(sb + 0x60);
    uint64_t blocks = le32(sb + 4);
    if (incompat & 0x80) /* 64bit */
        blocks |= (uint64_t)le32(sb + 0x150) << 32;
    if (log > 6 || !blocks || blocks > (uint64_t)INT64_MAX >> (10 + log) || (incompat & 8))
        return fail("Wrong image", "ext4 superblock makes no sense");
    o->fs_size = blocks << (10 + log);
    logf_("ext4 file system, %" PRIu64 " bytes", o->fs_size);
    if (o->fs_size > o->t->size)
        return fail("Image too big", "file system of %" PRIu64 " bytes for a target of %" PRIu64,
                    o->fs_size, o->t->size);
    if (o->total != UNKNOWN_SIZE && o->fs_size > o->total)
        return fail("File incomplete", "file system is larger than the image, %" PRIu64, o->total);
    return 0;
}

static int fsout_flush(struct fsout *o)
{
    if (!o->fill)
        return 0;
    if (!o->pos) { /* first piece: nothing is written before it was found good */
        if (ext4_check(o, o->buf, o->fill))
            return -1;
        ev_state("busy", "Writing system");
        o->head_len = o->fill;
        memcpy(o->head, o->buf, o->fill);
        o->dirty = true;
        if (fsout_wipe_head(o))
            return -1;
    } else if (target_write(o->t, o->buf, o->fill, o->pos)) {
        return -1;
    }
    sha256_update(&o->sha, o->buf, o->fill);
    o->pos += o->fill;
    o->fill = 0;
    /* Push the data out as we go. Otherwise the page cache takes a few hundred MB, the progress
     * runs ahead of the flash and the final fsync takes forever. */
    if (o->pos - o->synced >= 8 * MIB) {
        if (sync_file_range(o->t->fd, (off64_t)o->synced, (off64_t)(o->pos - o->synced),
                            SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE |
                                SYNC_FILE_RANGE_WAIT_AFTER) && errno != ESPIPE && errno != EINVAL &&
            errno != ENOSYS)
            return fail("Write error", "%s: %s", o->t->path, strerror(errno));
        posix_fadvise(o->t->fd, (off_t)o->synced, (off_t)(o->pos - o->synced), POSIX_FADV_DONTNEED);
        o->synced = o->pos;
    }
    /* Input consumed is the only measure that works for every format; 100 is reported when synced. */
    pthread_mutex_lock(&ring.mu);
    uint64_t used = ring.out, total = ring.total;
    pthread_mutex_unlock(&ring.mu);
    ev_percent(EV_WRITE, MIN(used, total - total / 100 - 1), total);
    return 0;
}

static int fsout_advance(struct fsout *o, size_t n)
{
    o->fill += n;
    return o->fill == MIB ? fsout_flush(o) : 0;
}

/* Copies n bytes, or everything if n is UNKNOWN_SIZE, without an extra buffer. */
static int fsout_copy(struct fsout *o, struct src *s, uint64_t n)
{
    while (n) {
        ssize_t r = src_read(s, o->buf + o->fill, (size_t)MIN((uint64_t)(MIB - o->fill), n));
        if (r < 0)
            return -1;
        if (!r)
            return n == UNKNOWN_SIZE ? 0 : fail("File incomplete", "image ends too early");
        if (n != UNKNOWN_SIZE)
            n -= (uint64_t)r;
        if (fsout_advance(o, (size_t)r))
            return -1;
    }
    return 0;
}

static int fsout_pattern(struct fsout *o, const uint8_t pat[4], uint64_t n)
{
    while (n) { /* block sizes are multiples of 4, so the pattern never has to be rotated */
        size_t part = (size_t)MIN((uint64_t)(MIB - o->fill), n);
        for (size_t i = 0; i < part; i++)
            o->buf[o->fill + i] = pat[i & 3];
        n -= part;
        if (ring_aborted())
            return fail(ring_aborted(), "aborted");
        if (fsout_advance(o, part))
            return -1;
    }
    return 0;
}

static int fsout_finish(struct fsout *o)
{
    if (fsout_flush(o))
        return -1;
    if (!o->pos || o->pos < o->fs_size)
        return fail("File incomplete", "only %" PRIu64 " bytes of the file system", o->pos);
    return 0;
}

static int fsout_commit(struct fsout *o, bool last)
{
    uint8_t want[32];
    sha256_final(&o->sha, want);
    /* The head goes in only when the rest is safely on flash. */
    if (target_sync(o->t) || target_write(o->t, o->head, o->head_len, 0) || target_sync(o->t))
        return -1;
    if (last)
        ev_percent(EV_WRITE, 1, 1);
    ev_state("verify", "Checking system");
    int r = target_verify(o->t, o->pos, want, true);
    return r > 0 ? fail("Write check failed", "root file system") : r;
}

static void fsout_close(struct fsout *o, bool ok)
{
    if (!ok && o->dirty) {
        logf_("userdata is incomplete, leaving it without a superblock");
        fsout_wipe_head(o);
    }
    free(o->buf);
    free(o->head);
}

struct sparse_hdr {
    uint32_t hdr_size, chunk_hdr_size, block, blocks, chunks;
};

static int sparse_parse(const uint8_t *h, struct sparse_hdr *sp)
{
    *sp = (struct sparse_hdr){ le16(h + 8), le16(h + 10), le32(h + 12), le32(h + 16), le32(h + 20) };
    if (le32(h) != 0xed26ff3a || le16(h + 4) != 1 || sp->hdr_size < 28 || sp->hdr_size > 4096 ||
        sp->chunk_hdr_size < 12 || sp->chunk_hdr_size > 4096 || !sp->block || sp->block % 4 ||
        sp->block > 16 * MIB || !sp->blocks)
        return fail("Damaged file", "bad sparse header");
    return 0;
}

static int sparse_copy(struct fsout *o, struct src *s, const struct sparse_hdr *sp)
{
    uint8_t h[4096];
    uint64_t done = 0;
    if (src_need(s, h, sp->hdr_size))
        return -1;
    for (uint32_t i = 0; i < sp->chunks; i++) {
        if (src_need(s, h, sp->chunk_hdr_size))
            return -1;
        uint32_t type = le16(h), blocks = le32(h + 4), total = le32(h + 8);
        uint64_t body = (uint64_t)total - sp->chunk_hdr_size; /* huge if total is too small */
        uint64_t bytes = (uint64_t)blocks * sp->block;
        uint8_t pat[4] = { 0 };
        if (total < sp->chunk_hdr_size || blocks > sp->blocks - done)
            return fail("Damaged file", "sparse chunk %u is too big", i);
        done += blocks;
        switch (type) {
        case 0xcac1: /* raw */
            if (body != bytes)
                return fail("Damaged file", "sparse chunk %u: size mismatch", i);
            if (fsout_copy(o, s, bytes))
                return -1;
            break;
        case 0xcac2: /* fill */
            if (body != 4)
                return fail("Damaged file", "sparse chunk %u: bad fill", i);
            if (src_need(s, pat, 4) || fsout_pattern(o, pat, bytes))
                return -1;
            break;
        case 0xcac3: /* "don't care": holes of the original file, which ext4 may rely on to read as
                      * zero (img2simg -s, uninitialised tables), and flash has old data there */
            if (body)
                return fail("Damaged file", "sparse chunk %u: bad hole", i);
            if (fsout_pattern(o, pat, bytes))
                return -1;
            break;
        case 0xcac4: /* CRC32; writers leave it out or 0, the read-back and SHA256SUMS do more */
            if (body != 4 || blocks)
                return fail("Damaged file", "sparse chunk %u: bad crc", i);
            if (src_need(s, pat, 4))
                return -1;
            break;
        default:
            return fail("Damaged file", "sparse chunk %u: unknown type %x", i, type);
        }
    }
    return done == sp->blocks ? 0 : fail("File incomplete", "sparse image has missing blocks");
}

/* ---- Job: boot image ------------------------------------------------------------------------- */

struct bootimg {
    uint8_t *buf; /* complete image, so nothing can go missing while it is written */
    size_t len;
};

static int boot_check(const uint8_t *p, uint64_t n)
{
    /* Header versions 0-2 have the page size where 3 and 4 have a reserved zero word, and old
     * vendor images have the size of a device tree table where the version is now. */
    if (n < 4096 || memcmp(p, "ANDROID!", 8))
        return fail("Wrong image", "not an Android boot image");
    uint32_t version = le32(p + 40), page = le32(p + 36), parts[6] = { 0 };
    if ((version == 3 || version == 4) && !page) {
        page = 4096;
        parts[0] = le32(p + 8);
        parts[1] = le32(p + 12);
        if (version == 4)
            parts[2] = le32(p + 1580); /* signature */
    } else {
        parts[0] = le32(p + 8);
        parts[1] = le32(p + 16);
        parts[2] = le32(p + 24);
        if (version > 4)
            parts[3] = version; /* dt_size */
        if (version == 1 || version == 2)
            parts[4] = le32(p + 1632); /* recovery dtbo */
        if (version == 2)
            parts[5] = le32(p + 1648); /* dtb */
    }
    if (page < 2048 || page > 65536 || (page & (page - 1)) || !parts[0])
        return fail("Wrong image", "boot image header makes no sense");
    uint64_t need = page;
    for (int i = 0; i < 6; i++)
        need += ((uint64_t)parts[i] + page - 1) / page * page;
    /* Some tools do not pad the last part to a full page. */
    if (n + page - 1 < need)
        return fail("File incomplete", "boot image needs %" PRIu64 " bytes, has %" PRIu64, need, n);
    return 0;
}

static int boot_load(struct bootimg *b, struct src *s)
{
    if (target_open(&cfg.boot))
        return -1;
    /* A boot partition is some ten MB; the limit protects the RAM if the target is a wrong one. */
    size_t max = (size_t)MIN(cfg.boot.size, (uint64_t)(128 * MIB));
    if (s->remain != UNKNOWN_SIZE && s->remain > max)
        return fail("Image too big", "boot image %" PRIu64 " bytes, limit %zu", s->remain, max);
    b->buf = malloc(max + 1); /* pages are only used when touched */
    if (!b->buf)
        return fail("Out of memory", "boot image");
    ssize_t r = src_read_full(s, b->buf, max + 1);
    if (r < 0)
        return -1;
    if ((size_t)r > max)
        return fail("Image too big", "boot image is larger than %zu bytes", max);
    b->len = (size_t)r;
    return boot_check(b->buf, b->len);
}

/* From the first byte on this must be finished, so it does not look at the network any more, and
 * a failed read-back is repeated: without a boot image the watch needs a cable. */
static int boot_commit(struct bootimg *b)
{
    struct sha256 sha;
    uint8_t want[32];
    sha256_init(&sha);
    sha256_update(&sha, b->buf, b->len);
    sha256_final(&sha, want);
    for (int attempt = 1; attempt <= 3; attempt++) {
        int r = 0;
        ev_state("busy", "Writing boot");
        for (size_t at = 0; !r && at < b->len; at += MIB) {
            r = target_write(&cfg.boot, b->buf + at, MIN(b->len - at, MIB), at);
            if (!r && !(r = target_sync(&cfg.boot)))
                ev_percent(EV_WRITE, at, b->len);
        }
        if (!r) {
            ev_percent(EV_WRITE, 1, 1);
            ev_state("verify", "Checking boot");
            r = target_verify(&cfg.boot, b->len, want, false);
        }
        if (!r)
            return 0;
        logf_("writing the boot image failed, attempt %d of 3", attempt);
    }
    return fail("Boot write failed", "the boot partition is NOT usable, flash again");
}

/* ---- Job: images and bundles ------------------------------------------------------------------ */

struct job {
    struct bootimg boot;
    bool have_boot, have_fs;
};

/*
 * One image. A boot image is only loaded here and written by the caller at the very end.
 * member/want: tar member that contains the image and its line in SHA256SUMS, or NULL.
 */
static int job_image(struct job *j, struct src *s, struct src *member, const uint8_t *want)
{
    struct src gz = { 0 };
    struct fsout o = { 0 };
    struct sparse_hdr sp;
    uint8_t got[32];
    int ret = -1;
    enum kind k = src_detect(s);
    if (k == K_GZIP) {
        if (gunzip_open(&gz, s))
            return -1;
        s = &gz;
        k = src_detect(s);
    }
    if (k == K_ERROR)
        goto out;
    logf_("image: %s", kind_name[k]);
    if ((k == K_BOOT && j->have_boot) || ((k == K_EXT4 || k == K_SPARSE) && j->have_fs)) {
        fail("Wrong bundle", "two images for the same target");
        goto out;
    }
    switch (k) {
    case K_BOOT:
        if (boot_load(&j->boot, s))
            goto out;
        break;
    case K_EXT4:
        if (fsout_open(&o, s->remain) || fsout_copy(&o, s, UNKNOWN_SIZE) || fsout_finish(&o))
            goto out;
        break;
    case K_SPARSE:
        if (s->peek_len < 28) {
            fail("File incomplete", "sparse header");
            goto out;
        }
        if (sparse_parse(s->peek, &sp) || fsout_open(&o, (uint64_t)sp.blocks * sp.block) ||
            sparse_copy(&o, s, &sp) || fsout_finish(&o))
            goto out;
        break;
    default:
        fail("Wrong image", "content is not a boot image, ext4, sparse or bundle");
        goto out;
    }
    if (src_expect_end(s))
        goto out;
    if (member) {
        /* A gzip member can end before its bytes do; hash all of them. */
        if (member != s && src_expect_end(member))
            goto out;
        sha256_final(&member->sha, got);
        if (memcmp(got, want, 32)) {
            fail("Checksum error", "member does not match SHA256SUMS");
            goto out;
        }
    }
    if (k == K_BOOT)
        j->have_boot = true;
    else if (fsout_commit(&o, !member))
        goto out;
    else
        j->have_fs = true;
    ret = 0;
out:
    if (o.t)
        fsout_close(&o, !ret);
    gunzip_close(&gz);
    return ret;
}

#define MAX_SUMS 16
struct sums {
    int n;
    struct { char name[101]; uint8_t sha[32]; bool seen; } e[MAX_SUMS];
};

static int hexval(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : (c |= 32) >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* Names are only compared, never used as a path. Still: a plain name is all we accept. */
static const char *plain_name(const char *name)
{
    if (!strncmp(name, "./", 2))
        name += 2;
    if (!*name || !strcmp(name, ".") || !strcmp(name, "..") || strchr(name, '/'))
        return NULL;
    for (const char *p = name; *p; p++)
        if ((unsigned char)*p < 32 || *p == 127)
            return NULL;
    return name;
}

/* Lines as sha256sum writes them: 64 hex digits, blank, blank or '*', name. */
static int sums_parse(struct sums *s, char *text)
{
    char *save = NULL;
    s->n = 0;
    for (char *l = strtok_r(text, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        size_t len = strlen(l);
        if (len && l[len - 1] == '\r')
            l[--len] = 0;
        if (!len || *l == '#')
            continue;
        const char *name = len > 66 && l[64] == ' ' ? plain_name(l + 66) : NULL;
        if (!name || strlen(name) > 100 || s->n == MAX_SUMS)
            return fail("Bad SHA256SUMS", "line %d", s->n + 1);
        for (int i = 0; i < 32; i++) {
            int hi = hexval(l[2 * i]), lo = hexval(l[2 * i + 1]);
            if (hi < 0 || lo < 0)
                return fail("Bad SHA256SUMS", "line %d: not a SHA-256", s->n + 1);
            s->e[s->n].sha[i] = (uint8_t)(hi << 4 | lo);
        }
        snprintf(s->e[s->n].name, sizeof(s->e[s->n].name), "%s", name);
        s->e[s->n++].seen = false;
    }
    return s->n ? 0 : fail("Bad SHA256SUMS", "it is empty");
}

static int tar_skip_padding(struct src *tar, uint64_t size)
{
    uint8_t pad[512];
    return size % 512 ? src_need(tar, pad, 512 - (size_t)(size % 512)) : 0;
}

/* Everything up to the end of the file must be padding. */
static int tar_tail(struct src *tar)
{
    uint8_t b[4096];
    for (uint64_t n = 0;;) {
        ssize_t r = src_read(tar, b, sizeof(b));
        if (r <= 0)
            return (int)r;
        n += (uint64_t)r;
        if (!all_zero(b, (size_t)r) || n > 64 * MIB) /* limit: a small gzip can unpack to TBs */
            return fail("Damaged file", "data after the end of the archive");
    }
}

static int job_bundle(struct job *j, struct src *tar)
{
    static struct sums sums;
    static struct src member;
    static char text[8193];
    uint8_t h[512];
    bool have_sums = false;

    logf_("bundle");
    /* Look at both targets first: better no update than half of one. */
    if ((cfg.boot.path && target_open(&cfg.boot)) ||
        (cfg.userdata.path && target_open(&cfg.userdata)))
        return -1;
    for (;;) {
        char raw[101];
        if (src_need(tar, h, 512))
            return -1; /* no end mark: truncated */
        if (all_zero(h, 512))
            break;
        if (!tar_checksum_ok(h))
            return fail("Damaged file", "tar header checksum");
        uint64_t size = tar_number(h + 124, 12);
        if (size > INT64_MAX - 512)
            return fail("Damaged file", "tar member size");
        if (tar->remain != UNKNOWN_SIZE && size > tar->remain)
            return fail("File incomplete", "tar member is longer than the archive");
        if ((h[156] == 'x' || h[156] == 'g') && size < sizeof(text)) {
            /* pax: time stamps and the like. A name or size in there only matters for names over
             * 100 characters and files over 8 GB, and those fail below. */
            if (src_need(tar, (uint8_t *)text, (size_t)size) || tar_skip_padding(tar, size))
                return -1;
            continue;
        }
        if (h[156] == '5' && !size)
            continue; /* the "./" of "tar c ." */
        memcpy(raw, h, 100);
        raw[100] = 0;
        const char *name = plain_name(raw);
        bool prefix = !memcmp(h + 257, "ustar\0", 6) && h[345];
        if (!name || prefix || (h[156] != '0' && h[156] != 0))
            return fail("Wrong bundle", "member is not a plain file with a plain name");
        logf_("member %s, %" PRIu64 " bytes", name, size);

        if (!have_sums) {
            if (strcmp(name, "SHA256SUMS"))
                return fail("No SHA256SUMS", "it must be the first member");
            if (size >= sizeof(text))
                return fail("Bad SHA256SUMS", "too big");
            if (src_need(tar, (uint8_t *)text, (size_t)size) || tar_skip_padding(tar, size))
                return -1;
            text[size] = 0;
            if (strlen(text) != size)
                return fail("Bad SHA256SUMS", "not a text");
            if (sums_parse(&sums, text))
                return -1;
            have_sums = true;
            continue;
        }
        int i = 0;
        while (i < sums.n && strcmp(sums.e[i].name, name))
            i++;
        if (i == sums.n)
            return fail("Wrong bundle", "member is not in SHA256SUMS");
        if (sums.e[i].seen)
            return fail("Wrong bundle", "member twice");
        sums.e[i].seen = true;
        memset(&member, 0, sizeof(member));
        member.fill = fill_member;
        member.parent = tar;
        member.left = member.remain = size;
        sha256_init(&member.sha);
        if (job_image(j, &member, &member, sums.e[i].sha) || tar_skip_padding(tar, size))
            return -1;
        ev_state("busy", "Receiving");
    }
    for (int i = 0; i < sums.n; i++)
        if (!sums.e[i].seen)
            return fail("File incomplete", "%s is in SHA256SUMS, but not in the bundle",
                        sums.e[i].name);
    return tar_tail(tar);
}

/* Returns 0 only if everything was written and read back correctly. */
static int job_run(void)
{
    static struct src top, gz; /* static: only one job at a time, and the stack stays small */
    struct job j = { 0 };
    struct src *s = &top;
    uint64_t t0 = now_ms();
    int ret = -1;

    job_error[0] = 0;
    memset(&top, 0, sizeof(top));
    memset(&gz, 0, sizeof(gz));
    top.fill = fill_ring;
    top.remain = ring.total;
    enum kind k = src_detect(s);
    if (k == K_GZIP) {
        if (gunzip_open(&gz, &top))
            goto out;
        s = &gz;
        k = src_detect(s);
    }
    if (k == K_ERROR || (k == K_TAR ? job_bundle(&j, s) : job_image(&j, s, NULL, NULL)))
        goto out;
    /* The file is complete and everything else is on flash: now the boot partition. */
    if (j.have_boot && boot_commit(&j.boot))
        goto out;
    ev_percent(EV_WRITE, 1, 1);
    ret = 0;
out:
    gunzip_close(&gz);
    free(j.boot.buf);
    target_close(&cfg.boot);
    target_close(&cfg.userdata);
    logf_("job %s after %" PRIu64 " ms", ret ? "FAILED" : "done", now_ms() - t0);
    ev_state(ret ? "error" : "done", ret ? job_error : "Update complete");
    return ret;
}

static void *job_thread(void *arg)
{
    int *result = arg;
    *result = job_run();
    pthread_mutex_lock(&ring.mu);
    ring.finished = true;
    pthread_mutex_unlock(&ring.mu);
    wake_main();
    return NULL;
}

/* ---- adb protocol ------------------------------------------------------------------------------ */

#define A_SYNC 0x434e5953u
#define A_CNXN 0x4e584e43u
#define A_AUTH 0x48545541u
#define A_OPEN 0x4e45504fu
#define A_OKAY 0x59414b4fu
#define A_CLSE 0x45534c43u
#define A_WRTE 0x45545257u
#define A_VERSION_MIN 0x01000000u
#define A_VERSION_SKIP_CHECKSUM 0x01000001u /* from here on data_check is not used */
#define MAX_PAYLOAD MIB
#define MAX_CONNS 4
#define WINDOW (4 * MIB) /* how far to ask ahead; hides the round trip time of Wi-Fi */

struct conn {
    int fd; /* -1: slot is free */
    unsigned id;
    bool online;            /* CNXN done */
    bool held;              /* payload waits for space in the ring (old sideload only) */
    uint32_t version;
    uint64_t born, last_rx;
    uint8_t hdr[24];
    size_t hdr_len, pay_len, pay_size;
    uint8_t *pay;
    uint8_t out[8192];      /* we only send small packets; a peer that lets them pile up is broken */
    size_t out_len;
};

static struct conn conns[MAX_CONNS];

static struct {
    enum { S_NONE, S_RUN, S_REPORT, S_CLOSING } state;
    struct conn *c;         /* NULL: the PC is gone, but the file had arrived completely */
    pthread_t thread;
    int result;
    uint32_t lid, rid;      /* stream ids: ours, theirs */
    bool legacy;            /* "sideload:": the PC pushes, instead of being asked for blocks */
    bool tx_busy;           /* our last WRTE is not acknowledged yet */
    uint64_t size, block, next, asked, received; /* bytes, except .next: block number */
    uint64_t deadline;
} sess;

static uint32_t next_lid = 1;
static volatile sig_atomic_t exit_code = -1; /* >= 0: leave the main loop */

static void session_lost(const char *why);

static void conn_close(struct conn *c, const char *why)
{
    if (c->fd < 0)
        return;
    logf_("client %u: closed: %s", c->id, why);
    close(c->fd);
    c->fd = -1;
    free(c->pay);
    c->pay = NULL;
    if (sess.c == c)
        session_lost("Connection lost");
}

static void conn_flush(struct conn *c)
{
    while (c->fd >= 0 && c->out_len) {
        ssize_t r = send(c->fd, c->out, c->out_len, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && errno != EAGAIN)
            conn_close(c, strerror(errno));
        if (r <= 0)
            return;
        c->out_len -= (size_t)r;
        memmove(c->out, c->out + r, c->out_len);
    }
}

static void conn_send(struct conn *c, uint32_t cmd, uint32_t a0, uint32_t a1, const void *data, size_t n)
{
    uint32_t sum = 0;
    if (c->fd < 0)
        return;
    if (n > sizeof(c->out) - 24 || c->out_len > sizeof(c->out) - 24 - n) {
        conn_close(c, "client does not read");
        return;
    }
    uint8_t *p = c->out + c->out_len;
    if (cmd == A_CNXN || c->version < A_VERSION_SKIP_CHECKSUM)
        for (size_t i = 0; i < n; i++)
            sum += ((const uint8_t *)data)[i];
    const uint32_t f[6] = { cmd, a0, a1, (uint32_t)n, sum, ~cmd };
    for (int i = 0; i < 6; i++)
        put_le32(p + 4 * i, f[i]);
    if (n)
        memcpy(p + 24, data, n);
    c->out_len += 24 + n;
    conn_flush(c);
}

/* Joins the job. In S_RUN it ends soon only if it has finished or the ring is aborted. */
static void session_join(void)
{
    pthread_join(sess.thread, NULL);
    free(ring.buf);
    ring.buf = NULL;
}

static void ring_set_abort(const char *why)
{
    pthread_mutex_lock(&ring.mu);
    ring.abort = why;
    pthread_cond_signal(&ring.cv);
    pthread_mutex_unlock(&ring.mu);
}

/* The PC or its stream went away. A file that is here completely still gets written. */
static void session_lost(const char *why)
{
    sess.c = NULL;
    if (sess.state == S_RUN && sess.received == sess.size) {
        logf_("%s, but the file is complete: going on", why);
        return;
    }
    if (sess.state == S_RUN) {
        ring_set_abort(why);
        session_join();
    }
    sess.state = S_NONE;
}

static bool session_start(struct conn *c, uint32_t rid, uint64_t size, uint64_t block, bool legacy)
{
    memset(&sess, 0, sizeof(sess));
    pthread_mutex_lock(&ring.mu);
    ring.buf = malloc(cfg.buffer);
    ring.cap = cfg.buffer;
    ring.in = ring.out = 0;
    ring.total = size;
    ring.abort = NULL;
    ring.want_space = ring.finished = false;
    pthread_mutex_unlock(&ring.mu);
    if (!ring.buf) {
        ev_state("error", "Out of memory");
        return false;
    }
    ev_begin();
    if (pthread_create(&sess.thread, NULL, job_thread, &sess.result)) {
        free(ring.buf);
        ring.buf = NULL;
        ev_state("error", "Out of memory");
        return false;
    }
    sess.state = S_RUN;
    sess.c = c;
    sess.lid = next_lid++;
    sess.rid = rid;
    sess.legacy = legacy;
    sess.size = size;
    sess.block = block;
    logf_("client %u: sideload of %" PRIu64 " bytes%s", c->id, size, legacy ? " (old protocol)" : "");
    return true;
}

static void session_data(const uint8_t *p, size_t n)
{
    ring_write(p, n);
    sess.received += n;
    ev_percent(EV_DOWNLOAD, sess.received, sess.size);
}

/* Asks for every block that fits into the window and into the ring, many in one packet. */
static void session_ask(uint64_t space_end)
{
    char req[64 * 8 + 1];
    size_t n = 0;
    while (sess.asked < sess.size && n < 64 * 8) {
        uint64_t end = MIN(sess.asked + sess.block, sess.size);
        if (end > space_end || (end - sess.received > WINDOW && sess.asked != sess.received))
            break;
        snprintf(req + n, 9, "%08u", (unsigned)sess.next++);
        n += 8;
        sess.asked = end;
    }
    if (n) {
        sess.tx_busy = true;
        sess.c->last_rx = now_ms(); /* the PC was idle because we did not ask */
        conn_send(sess.c, A_WRTE, sess.lid, sess.rid, req, n);
    }
}

/* Does whatever is possible now; called after every event of the main loop. */
static void session_pump(void)
{
    struct conn *c = sess.c;
    if (sess.state == S_NONE)
        return;
    pthread_mutex_lock(&ring.mu);
    uint64_t space_end = ring.out + ring.cap;
    bool finished = ring.finished;
    ring.want_space = sess.received < sess.size;
    pthread_mutex_unlock(&ring.mu);

    if (sess.state == S_RUN && finished) {
        session_join();
        sess.state = c ? S_REPORT : S_NONE;
        sess.deadline = now_ms() + cfg.timeout_ms;
    }
    if (c && c->held && (sess.state != S_RUN || sess.received + c->pay_size <= space_end)) {
        if (sess.state == S_RUN)
            session_data(c->pay, c->pay_size);
        c->held = false;
        c->hdr_len = 0;
        c->last_rx = now_ms();
        conn_send(c, A_OKAY, sess.lid, sess.rid, NULL, 0);
    }
    /* conn_send() can close the connection, and with it the session: look at sess.c again. */
    if (sess.c && sess.state == S_RUN && !sess.legacy && !sess.tx_busy)
        session_ask(space_end);
    if (sess.c && sess.state == S_REPORT && !sess.tx_busy) {
        char msg[40];
        size_t len = strlen(job_error);
        if (!sess.legacy)
            snprintf(msg, sizeof(msg), "%s", sess.result ? "FAILFAIL" : "DONEDONE");
        else if (sess.result)
            snprintf(msg, sizeof(msg), "FAIL%04x%s", (unsigned)len, job_error);
        else
            snprintf(msg, sizeof(msg), "OKAY");
        sess.state = S_CLOSING;
        sess.tx_busy = true;
        /* The PC closes the stream when it has read that; closing first could lose it. */
        sess.deadline = now_ms() + 5000;
        conn_send(c, A_WRTE, sess.lid, sess.rid, msg, strlen(msg));
    }
}

static void session_timeouts(void)
{
    uint64_t now = now_ms();
    if (!sess.c)
        return;
    if ((sess.state == S_REPORT || sess.state == S_CLOSING) && now > sess.deadline) {
        conn_send(sess.c, A_CLSE, sess.lid, sess.rid, NULL, 0);
        sess.c = NULL;
        sess.state = S_NONE;
    } else if (sess.state == S_RUN && !sess.c->held &&
               (sess.legacy ? sess.received < sess.size : sess.asked > sess.received || sess.tx_busy) &&
               now - sess.c->last_rx > cfg.timeout_ms) {
        conn_close(sess.c, "timeout, the PC sends nothing");
    }
}

static bool parse_u64(const char **p, uint64_t max, uint64_t *v)
{
    const char *s = *p;
    for (*v = 0; *s >= '0' && *s <= '9'; s++) {
        *v = *v * 10 + (uint64_t)(*s - '0');
        if (*v > max)
            return false;
    }
    bool ok = s != *p;
    *p = s;
    return ok;
}

/* Returns the reason for a refusal, or NULL. */
static const char *handle_open(struct conn *c, uint32_t rid)
{
    char svc[128];
    uint64_t size = 0, block = 0;
    size_t n = c->pay_size;
    if (!rid || n >= sizeof(svc))
        return "malformed OPEN";
    memcpy(svc, c->pay, n);
    svc[n] = 0;
    for (size_t i = 0; svc[i]; i++)
        if (svc[i] < 32 || svc[i] > 126)
            svc[i] = '?'; /* goes to the log */
    logf_("client %u: open \"%s\"", c->id, svc);

    bool host = !strncmp(svc, "sideload-host:", 14), legacy = !strncmp(svc, "sideload:", 9);
    bool reboot = !strncmp(svc, "reboot:", 7);
    if (!host && !legacy && !reboot)
        return "service not available";
    if (sess.state == S_CLOSING && sess.c == c) { /* the next command can be faster than CLSE */
        conn_send(c, A_CLSE, sess.lid, sess.rid, NULL, 0);
        sess.c = NULL;
        sess.state = S_NONE;
    }
    if (sess.state != S_NONE)
        return "a transfer is running";
    if (reboot) {
        const char *to = svc + 7;
        int code = !*to ? EXIT_REBOOT : !strcmp(to, "bootloader") ? EXIT_REBOOT_BOOTLOADER
                   : !strcmp(to, "recovery") ? EXIT_REBOOT_RECOVERY : -1;
        if (code < 0)
            return "unknown reboot target";
        uint32_t lid = next_lid++;
        conn_send(c, A_OKAY, lid, rid, NULL, 0);
        conn_send(c, A_CLSE, lid, rid, NULL, 0);
        ev_state("busy", "Restarting");
        exit_code = code;
        return NULL;
    }
    const char *p = svc + (host ? 14 : 9);
    if (!parse_u64(&p, INT64_MAX / 2, &size) || !size)
        return "bad size";
    if (host && (*p++ != ':' || !parse_u64(&p, MAX_PAYLOAD, &block) || block < 512))
        return "bad block size";
    if (*p || (host && (size - 1) / block > 99999999)) /* block numbers have eight digits */
        return "bad size";
    if (!session_start(c, rid, size, block, legacy))
        return "out of memory";
    conn_send(c, A_OKAY, sess.lid, rid, NULL, 0);
    return NULL;
}

/* One complete packet. Returns NULL, or why the connection has to be closed. */
static const char *handle_packet(struct conn *c)
{
    uint32_t cmd = le32(c->hdr), a0 = le32(c->hdr + 4), a1 = le32(c->hdr + 8), sum = 0;
    size_t n = c->pay_size;
    char banner[256];

    if (cmd != A_CNXN && !c->online)
        return cmd == A_AUTH ? NULL : "packet before CNXN";
    if (cmd != A_CNXN && c->version < A_VERSION_SKIP_CHECKSUM) {
        for (size_t i = 0; i < n; i++)
            sum += c->pay[i];
        if (sum != le32(c->hdr + 16))
            return "wrong packet checksum";
    }
    bool ours = sess.c == c && a1 == sess.lid && a0 == sess.rid;
    switch (cmd) {
    case A_CNXN:
        if (a0 < A_VERSION_MIN || a1 < 4096)
            return "unsupported protocol version";
        if (sess.c == c)
            session_lost("Connection lost"); /* the PC started over */
        c->version = MIN(a0, cfg.adb_version);
        c->online = true;
        snprintf(banner, sizeof(banner), "sideload::ro.product.name=%.48s;ro.product.model=%.48s;"
                 "ro.product.device=%.48s;", cfg.name, cfg.model, cfg.device);
        logf_("client %u: online, version %08x, payload %u", c->id, c->version, a1);
        conn_send(c, A_CNXN, cfg.adb_version, MAX_PAYLOAD, banner, strlen(banner));
        return NULL;
    case A_OPEN: {
        const char *why = handle_open(c, a0);
        if (why) {
            logf_("client %u: refused: %s", c->id, why);
            conn_send(c, A_CLSE, 0, a0, NULL, 0);
        }
        return NULL;
    }
    case A_OKAY:
        if (ours)
            sess.tx_busy = false;
        return NULL;
    case A_WRTE:
        if (!ours) {
            conn_send(c, A_CLSE, a1, a0, NULL, 0);
            return NULL;
        }
        if (sess.state == S_RUN) {
            if (n > (sess.legacy ? sess.size : sess.asked) - sess.received)
                return "more data than asked for";
            c->held = true; /* session_pump() takes it from here, usually at once */
            return NULL;
        }
        conn_send(c, A_OKAY, sess.lid, sess.rid, NULL, 0); /* job is over: discard */
        return NULL;
    case A_CLSE:
        /* A CLSE with id 0 refuses an OPEN; we never send one. */
        if (ours) {
            conn_send(c, A_CLSE, sess.lid, sess.rid, NULL, 0);
            if (sess.c == c)
                session_lost("Canceled by PC");
        }
        return NULL;
    case A_SYNC:
    case A_AUTH:
        return NULL;
    default:
        return "unknown command";
    }
}

/* Reads what is there, but not more than a few packets, so that everybody gets a turn. */
static void conn_readable(struct conn *c)
{
    for (int budget = 16; budget && c->fd >= 0 && !c->held; budget--) {
        bool in_hdr = c->hdr_len < 24;
        ssize_t r = in_hdr ? recv(c->fd, c->hdr + c->hdr_len, 24 - c->hdr_len, 0)
                           : recv(c->fd, c->pay + c->pay_len, c->pay_size - c->pay_len, 0);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && errno == EAGAIN)
            return;
        if (r <= 0) {
            conn_close(c, r ? strerror(errno) : "end of connection");
            return;
        }
        c->last_rx = now_ms();
        if (in_hdr) {
            c->hdr_len += (size_t)r;
            if (c->hdr_len < 24)
                continue;
            uint32_t n = le32(c->hdr + 12);
            if (le32(c->hdr) != ~le32(c->hdr + 20) || n > (c->online ? MAX_PAYLOAD : 4096)) {
                conn_close(c, "not an adb packet");
                return;
            }
            c->pay_size = n;
            c->pay_len = 0;
            if (n && !c->pay && !(c->pay = malloc(MAX_PAYLOAD))) {
                conn_close(c, "out of memory");
                return;
            }
        } else {
            c->pay_len += (size_t)r;
        }
        if (c->pay_len < c->pay_size)
            continue;
        const char *why = handle_packet(c);
        if (why) {
            conn_close(c, why);
            return;
        }
        if (!c->held)
            c->hdr_len = 0;
        session_pump();
    }
}

static void conn_accept(int lfd)
{
    static unsigned ids;
    struct sockaddr_in a;
    socklen_t alen = sizeof(a);
    struct conn *c = NULL;
    const int one = 1, idle = 10, intvl = 5, cnt = 4;
    int fd = accept4(lfd, (struct sockaddr *)&a, &alen, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return;
    /* All slots taken: the oldest one without a transfer is most likely a dead one. */
    for (int i = 0; i < MAX_CONNS; i++) {
        struct conn *k = &conns[i];
        if (k->fd < 0) {
            c = k;
            break;
        }
        if (k != sess.c && (!c || k->born < c->born))
            c = k;
    }
    conn_close(c, "replaced by a new client");
    /* Wi-Fi drops without a word: keepalive finds that out while we wait in silence. */
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    memset(c, 0, sizeof(*c));
    c->fd = fd;
    c->id = ++ids;
    c->born = c->last_rx = now_ms();
    logf_("client %u: from %s:%u", c->id, inet_ntoa(a.sin_addr), ntohs(a.sin_port));
}

static void main_loop(int lfd)
{
    while (exit_code < 0) {
        struct pollfd p[2 + MAX_CONNS] = { { .fd = lfd, .events = POLLIN },
                                           { .fd = wake_fd, .events = POLLIN } };
        bool any = false, online = false;
        uint64_t n;
        for (int i = 0; i < MAX_CONNS; i++) {
            struct conn *c = &conns[i];
            any |= c->fd >= 0;
            p[2 + i].fd = c->fd; /* poll() skips -1 */
            p[2 + i].events = (short)((c->held ? 0 : POLLIN) | (c->out_len ? POLLOUT : 0));
        }
        if (poll(p, 2 + MAX_CONNS, any || sess.state != S_NONE ? 200 : 1000) < 0) {
            if (errno == EINTR)
                continue;
            logf_("poll: %s", strerror(errno));
            exit_code = EXIT_FATAL;
            break;
        }
        if ((p[1].revents & POLLIN) && read(wake_fd, &n, sizeof(n)) < 0)
            logf_("eventfd: %s", strerror(errno));
        for (int i = 0; i < MAX_CONNS; i++) {
            struct conn *c = &conns[i];
            if (c->fd < 0 || c->fd != p[2 + i].fd)
                continue;
            if (p[2 + i].revents & POLLOUT)
                conn_flush(c);
            if (c->held && (p[2 + i].revents & (POLLERR | POLLHUP)))
                conn_close(c, "connection broken");
            else if (p[2 + i].revents & (POLLIN | POLLERR | POLLHUP))
                conn_readable(c);
            if (c->fd >= 0 && !c->online && now_ms() - c->born > 10000)
                conn_close(c, "no CNXN");
        }
        session_pump();
        session_timeouts();
        if (p[0].revents & POLLIN)
            conn_accept(lfd); /* after the loop: it may reuse a slot of p[] */
        for (int i = 0; i < MAX_CONNS; i++)
            online |= conns[i].fd >= 0 && conns[i].online;
        if (exit_code < 0) /* "Restarting" is the last word */
            ev_tick(sess.state == S_RUN, online);
    }
}

static void on_signal(int sig)
{
    int e = errno;
    (void)sig;
    exit_code = EXIT_OK;
    wake_main();
    errno = e;
}

static int listen_on(const char *spec)
{
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(5555) };
    char host[64];
    const int one = 1;
    const char *colon = strchr(spec, ':');
    socklen_t alen = sizeof(a);
    snprintf(host, sizeof(host), "%.*s", colon ? (int)(colon - spec) : (int)strlen(spec), spec);
    if (colon) {
        const char *p = colon + 1;
        uint64_t port;
        if (!parse_u64(&p, 65535, &port) || *p)
            return -1;
        a.sin_port = htons((uint16_t)port);
    }
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1)
        return -1;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(fd, IPPROTO_IP, IP_FREEBIND, &one, sizeof(one)); /* the interface may come up later */
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) || listen(fd, 8) ||
        getsockname(fd, (struct sockaddr *)&a, &alen)) {
        logf_("%s: %s", spec, strerror(errno));
        close(fd);
        return -1;
    }
    logf_("listening on %s:%u", host, ntohs(a.sin_port));
    return fd;
}

#ifndef FLASHD_NO_MAIN
static void usage(FILE *f)
{
    fputs("usage: recovery-flashd [--boot DEV] [--userdata DEV] [options]\n"
          "  --boot DEV           partition for boot images\n"
          "  --userdata DEV       partition for root file systems\n"
          "  --listen ADDR[:PORT] default 0.0.0.0:5555\n"
          "  --name/--model/--device TEXT  shown by \"adb devices -l\"\n"
          "  --buffer MIB         receive buffer, power of two, default 64\n"
          "  --timeout SECONDS    give up if the PC sends nothing, default 30\n"
          "  --allow-files        targets may be regular files (tests)\n"
          "  --adb-v0             offer protocol version 0x01000000 (tests)\n"
          "exit: 0 SIGTERM, 1 fatal, 2 usage, 10 adb reboot, 11 reboot bootloader, 12 reboot recovery\n",
          f);
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "boot", 1, 0, 'b' }, { "userdata", 1, 0, 'u' }, { "listen", 1, 0, 'l' },
        { "name", 1, 0, 'n' }, { "model", 1, 0, 'm' }, { "device", 1, 0, 'd' },
        { "buffer", 1, 0, 'B' }, { "timeout", 1, 0, 't' }, { "allow-files", 0, 0, 'f' },
        { "adb-v0", 0, 0, '0' }, { "help", 0, 0, 'h' }, { 0 } };
    const char *addr = "0.0.0.0:5555";
    struct sigaction sa = { .sa_handler = on_signal };
    struct stat sb, su;
    uint64_t v;
    int o;
    while ((o = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        const char *p = optarg;
        switch (o) {
        case 'b': cfg.boot.path = optarg; break;
        case 'u': cfg.userdata.path = optarg; break;
        case 'l': addr = optarg; break;
        case 'n': cfg.name = optarg; break;
        case 'm': cfg.model = optarg; break;
        case 'd': cfg.device = optarg; break;
        case 'f': cfg.allow_files = true; break;
        case '0': cfg.adb_version = A_VERSION_MIN; break;
        case 'B':
            if (!parse_u64(&p, 512, &v) || *p || v < 2 || (v & (v - 1)))
                goto bad;
            cfg.buffer = (size_t)v * MIB;
            break;
        case 't':
            if (!parse_u64(&p, 3600, &v) || *p || !v)
                goto bad;
            cfg.timeout_ms = (unsigned)v * 1000;
            break;
        case 'h': usage(stdout); return EXIT_OK;
        default: goto bad;
        }
    }
    if (optind != argc || (!cfg.boot.path && !cfg.userdata.path))
        goto bad;
    if (cfg.boot.path && cfg.userdata.path && !stat(cfg.boot.path, &sb) && !stat(cfg.userdata.path, &su) &&
        ((sb.st_dev == su.st_dev && sb.st_ino == su.st_ino) ||
         (S_ISBLK(sb.st_mode) && S_ISBLK(su.st_mode) && sb.st_rdev == su.st_rdev))) {
        logf_("boot and userdata are the same device");
        return EXIT_USAGE;
    }
    for (int i = 0; i < MAX_CONNS; i++)
        conns[i].fd = -1;
    wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    int lfd = listen_on(addr);
    if (lfd < 0 || wake_fd < 0) {
        logf_("cannot listen on %s", addr);
        return EXIT_FATAL;
    }
    signal(SIGPIPE, SIG_IGN);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    ev_state("idle", "Waiting for PC");
    main_loop(lfd);

    /* A boot image that is just being written is finished first; anything else is given up. */
    if (sess.state == S_RUN) {
        ring_set_abort("Stopped");
        session_join();
    }
    sess.state = S_NONE;
    sess.c = NULL;
    for (int i = 0; i < MAX_CONNS; i++) {
        struct pollfd p = { .fd = conns[i].fd, .events = POLLIN };
        conn_flush(&conns[i]);
        if (conns[i].fd < 0)
            continue;
        shutdown(conns[i].fd, SHUT_WR); /* let the PC read the answer to "adb reboot" */
        poll(&p, 1, 300);
        conn_close(&conns[i], "exit");
    }
    close(lfd);
    logf_("exit %d", (int)exit_code);
    return (int)exit_code;
bad:
    usage(stderr);
    return EXIT_USAGE;
}
#endif
