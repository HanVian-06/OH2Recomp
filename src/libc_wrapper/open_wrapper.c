/*
 * open_wrapper.c — Darwin open/fopen/lseek/read/pread/mmap wrappers,
 * bundle path translation, multi-component case-insensitive lookup, and
 * live oh2-ios.pak I/O telemetry.
 */

#include "libc_wrapper.h"

#include <android/log.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <utime.h>

static char g_bundle_root[512] = "/sdcard/Android/data/com.oceanhorn2.port/files";
static pthread_mutex_t g_pak_io_lock = PTHREAD_MUTEX_INITIALIZER;

/* Optional fact-driven memory trace: off unless <bundle_root>/.oh2_vmem_log exists.
 * Emits to logcat tag OH2_VMEM AND appends to <bundle_root>/oh2_vmem_events.log
 * (capped at 8 MiB) so the pre-crash evidence survives logcat ring-buffer rotation. */
static int g_vmem_log_enabled = 0;
static int g_vmem_logcat_enabled = 0;
static uint32_t g_recover_count = 0;
static int g_vmem_file_fd = -1;
static size_t g_vmem_file_bytes = 0;
static uint32_t g_vmem_log_count = 0;
static pthread_mutex_t g_vmem_lock = PTHREAD_MUTEX_INITIALIZER;
#define OH2_VMEM_TRACK_MAX 32768
#define OH2_VMEM_LOG_MAX   300000
#define OH2_VMEM_FILE_MAX  (32ULL * 1024 * 1024)
typedef struct {
    uintptr_t ptr;
    size_t    len;
    char      kind[12];
} Oh2VmemTrack;
static Oh2VmemTrack g_vmem_track[OH2_VMEM_TRACK_MAX];
static uint32_t g_vmem_track_pos = 0;

int oh2_vmem_log_enabled(void) {
    return __atomic_load_n(&g_vmem_log_enabled, __ATOMIC_RELAXED);
}

/* Must be called with g_vmem_lock held. */
static void vmem_emit_locked(const char *line) {
    uint32_t n = ++g_vmem_log_count;
    if (__atomic_load_n(&g_vmem_logcat_enabled, __ATOMIC_RELAXED) && n <= OH2_VMEM_LOG_MAX) {
        __android_log_print(ANDROID_LOG_INFO, "OH2_VMEM", "%s #%u", line, n);
    }
    if (g_vmem_file_fd >= 0) {
        char buf[320];
        int wr = snprintf(buf, sizeof(buf), "%s #%u\n", line, n);
        if (wr > 0) {
            size_t wlen = (size_t)wr < sizeof(buf) ? (size_t)wr : sizeof(buf) - 1;
            /* Rolling window: keep the most recent events before a crash. */
            if (g_vmem_file_bytes + wlen > OH2_VMEM_FILE_MAX) {
                ftruncate(g_vmem_file_fd, 0);
                lseek(g_vmem_file_fd, 0, SEEK_SET);
                g_vmem_file_bytes = 0;
            }
            ssize_t wrote = write(g_vmem_file_fd, buf, wlen);
            if (wrote > 0) g_vmem_file_bytes += (size_t)wrote;
        }
    }
}

void oh2_vmem_note(const char *fmt, ...) {
    if (!__atomic_load_n(&g_vmem_log_enabled, __ATOMIC_RELAXED)) return;
    char line[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_vmem_lock);
    vmem_emit_locked(line);
    pthread_mutex_unlock(&g_vmem_lock);
}

int oh2_vmem_lookup(const void *ptr, size_t *out_len, char *out_kind, size_t out_kind_sz) {
    if (!ptr) return 0;
    uintptr_t p = (uintptr_t)ptr;
    pthread_mutex_lock(&g_vmem_lock);
    int found = 0;
    for (uint32_t i = 0; i < OH2_VMEM_TRACK_MAX; ++i) {
        Oh2VmemTrack *t = &g_vmem_track[i];
        if (t->ptr == p && t->ptr != 0) {
            if (out_len) *out_len = t->len;
            if (out_kind && out_kind_sz) snprintf(out_kind, out_kind_sz, "%s", t->kind);
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_vmem_lock);
    return found;
}

void oh2_vmem_log(const char *kind, const void *ptr, size_t len) {
    if (!ptr || !kind) return;
    /* The allocation ring is maintained ALWAYS (low overhead, no disk I/O) so
     * the always-on crash logger can identify the owner of a faulting pointer
     * even when the verbose .oh2_vmem_log trace is off. */
    int verbose = __atomic_load_n(&g_vmem_log_enabled, __ATOMIC_RELAXED);
    uintptr_t p = (uintptr_t)ptr;
    char line[300];
    pthread_mutex_lock(&g_vmem_lock);
    if (strcmp(kind, "FREE") == 0) {
        int tracked = 0;
        char was[64] = "";
        for (uint32_t i = 0; i < OH2_VMEM_TRACK_MAX; ++i) {
            Oh2VmemTrack *t = &g_vmem_track[i];
            if (t->ptr == p && t->ptr != 0) {
                tracked = 1;
                if (verbose) snprintf(was, sizeof(was), " (was %s 0x%zx)", t->kind, t->len);
                memset(t, 0, sizeof(*t));
                break;
            }
        }
        /* Only log frees of tracked (>=256B) allocations: untracked small
         * objects are ~1000x more numerous and would flush the rolling window. */
        if (verbose && tracked) {
            snprintf(line, sizeof(line), "FREE ptr=%p%s", ptr, was);
            vmem_emit_locked(line);
        }
        pthread_mutex_unlock(&g_vmem_lock);
        if (verbose && tracked && (p & 0xf) != 0) {
            oh2_vmem_note("ALIGN_BAD FREE ptr=%p mod16=%zu", ptr, (size_t)(p & 0xf));
        }
        return;
    }
    if (strcmp(kind, "VMFREE") == 0) {
        if (verbose) {
            snprintf(line, sizeof(line), "VMFREE ptr=%p len=0x%zx", ptr, len);
            vmem_emit_locked(line);
        }
        for (uint32_t i = 0; i < OH2_VMEM_TRACK_MAX; ++i) {
            if (g_vmem_track[i].ptr == p) memset(&g_vmem_track[i], 0, sizeof(g_vmem_track[i]));
        }
        pthread_mutex_unlock(&g_vmem_lock);
        return;
    }
    Oh2VmemTrack *slot = &g_vmem_track[g_vmem_track_pos];
    g_vmem_track_pos = (g_vmem_track_pos + 1) % OH2_VMEM_TRACK_MAX;
    slot->ptr = p;
    slot->len = len;
    snprintf(slot->kind, sizeof(slot->kind), "%s", kind);
    if (verbose) {
        snprintf(line, sizeof(line), "%s ptr=%p len=0x%zx", kind, ptr, len);
        vmem_emit_locked(line);
    }
    pthread_mutex_unlock(&g_vmem_lock);
    if (verbose && (strcmp(kind, "MALLOC") == 0 || strcmp(kind, "VMALLOC") == 0) && (p & 0xf) != 0) {
        oh2_vmem_note("ALIGN_BAD %s ptr=%p len=0x%zx mod16=%zu", kind, ptr, len, (size_t)(p & 0xf));
    }
}

typedef struct {
    int      in_use;
    int      fd;
    uint64_t pos;
    uint64_t size;
} TrackedPakFd;

static TrackedPakFd g_tracked_fds[16];
static Oh2PakIoTelemetry g_pak_telemetry;
static void *g_pak_ro_mmap = NULL;
static size_t g_pak_ro_mmap_size = 0;

static int is_oh2_pak_path(const char *path) {
    if (!path) return 0;
    size_t len = strlen(path);
    const char *needle = "oh2-ios.pak";
    size_t nlen = strlen(needle);
    if (len < nlen) return 0;
    return strcasecmp(path + len - nlen, needle) == 0;
}

static void record_pak_span_locked(uint64_t offset, uint64_t len) {
    if (len == 0) return;
    uint64_t end = offset + len;
    g_pak_telemetry.total_bytes_read += len;

    /* Footer bounds: [2430963402, 2430963623) */
    if (offset <= OH2_PAK_FOOTER_OFFSET && end >= OH2_PAK_EXPECTED_SIZE) {
        g_pak_telemetry.footer_read = 1;
    } else if (end > OH2_PAK_FOOTER_OFFSET && offset < OH2_PAK_EXPECTED_SIZE) {
        g_pak_telemetry.footer_read = 1;
    }

    /* Index bounds: [2427412912, 2430963402) (3,550,490 bytes) */
    uint64_t ov_start = (offset > OH2_PAK_INDEX_OFFSET) ? offset : OH2_PAK_INDEX_OFFSET;
    uint64_t ov_end   = (end < OH2_PAK_INDEX_END) ? end : OH2_PAK_INDEX_END;
    if (ov_end > ov_start) {
        g_pak_telemetry.index_bytes_read += (ov_end - ov_start);
        if (g_pak_telemetry.index_bytes_read >= OH2_PAK_INDEX_SIZE) {
            g_pak_telemetry.index_read_complete = 1;
        }
    }

    /* Asset reads inside pak data region after index read */
    if (offset < OH2_PAK_INDEX_OFFSET && g_pak_telemetry.index_read_complete) {
        g_pak_telemetry.asset_reads_after_index++;
    }
}

void oh2_pak_telemetry_reset(void) {
    pthread_mutex_lock(&g_pak_io_lock);
    memset(&g_pak_telemetry, 0, sizeof(g_pak_telemetry));
    memset(g_tracked_fds, 0, sizeof(g_tracked_fds));
    pthread_mutex_unlock(&g_pak_io_lock);
}

void oh2_pak_telemetry_get(Oh2PakIoTelemetry *out) {
    if (!out) return;
    pthread_mutex_lock(&g_pak_io_lock);
    memcpy(out, &g_pak_telemetry, sizeof(*out));
    pthread_mutex_unlock(&g_pak_io_lock);
}

void oh2_pak_telemetry_track_fd_open(int fd, const char *resolved_path) {
    if (fd < 0 || !is_oh2_pak_path(resolved_path)) return;
    struct stat st;
    uint64_t sz = (fstat(fd, &st) == 0) ? (uint64_t)st.st_size : 0ULL;

    pthread_mutex_lock(&g_pak_io_lock);
    g_pak_telemetry.opened_by_ue4 = 1;
    snprintf(g_pak_telemetry.opened_path, sizeof(g_pak_telemetry.opened_path), "%s", resolved_path);
    if (sz > 0) {
        g_pak_telemetry.fstat_size = sz;
        if (!g_pak_ro_mmap) {
            void *mp = oh2_darwin_mmap_file_isolated(NULL, (size_t)sz,
                                                     PROT_READ, MAP_PRIVATE, fd, 0);
            if (mp != MAP_FAILED) {
                g_pak_ro_mmap = mp;
                g_pak_ro_mmap_size = (size_t)sz;
            }
        }
    }
    for (int i = 0; i < 16; ++i) {
        if (!g_tracked_fds[i].in_use || g_tracked_fds[i].fd == fd) {
            g_tracked_fds[i].in_use = 1;
            g_tracked_fds[i].fd     = fd;
            g_tracked_fds[i].pos    = 0;
            g_tracked_fds[i].size   = sz;
            break;
        }
    }
    pthread_mutex_unlock(&g_pak_io_lock);
}

void oh2_pak_telemetry_track_fd_close(int fd) {
    if (fd < 0) return;
    pthread_mutex_lock(&g_pak_io_lock);
    for (int i = 0; i < 16; ++i) {
        if (g_tracked_fds[i].in_use && g_tracked_fds[i].fd == fd) {
            g_tracked_fds[i].in_use = 0;
            g_tracked_fds[i].fd     = -1;
        }
    }
    pthread_mutex_unlock(&g_pak_io_lock);
}

void oh2_pak_telemetry_record_fstat(int fd, uint64_t size) {
    if (fd < 0) return;
    pthread_mutex_lock(&g_pak_io_lock);
    for (int i = 0; i < 16; ++i) {
        if (g_tracked_fds[i].in_use && g_tracked_fds[i].fd == fd) {
            g_pak_telemetry.fstat_size = size;
            g_tracked_fds[i].size = size;
            break;
        }
    }
    pthread_mutex_unlock(&g_pak_io_lock);
}

void oh2_pak_telemetry_record_mmap(int fd, uint64_t offset, size_t len) {
    if (fd < 0) return;
    pthread_mutex_lock(&g_pak_io_lock);
    for (int i = 0; i < 16; ++i) {
        if (g_tracked_fds[i].in_use && g_tracked_fds[i].fd == fd) {
            g_pak_telemetry.mmap_count++;
            record_pak_span_locked(offset, (uint64_t)len);
            break;
        }
    }
    pthread_mutex_unlock(&g_pak_io_lock);
}

static TrackedPakFd *find_tracked_fd_locked(int fd) {
    for (int i = 0; i < 16; ++i) {
        if (g_tracked_fds[i].in_use && g_tracked_fds[i].fd == fd) {
            return &g_tracked_fds[i];
        }
    }
    return NULL;
}

/* Android reserves a 1GB PROT_NONE "[anon:libwebview reservation]" window at a random
 * address. The ported iOS game dereferences a stale PhysX pointer in one fixed scene;
 * on iOS that address lands in ordinary readable/writable heap, but on the vivo Pad 2
 * it lands inside this PROT_NONE reservation and triggers a deterministic SIGSEGV.
 * This process never creates a WebView, so promote only that confirmed PROT_NONE
 * reservation to RW once at startup. mprotect only changes VMA permissions: physical
 * pages are faulted in on demand and initialized to zero by the kernel. */
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

static uintptr_t g_res_lo = 0, g_res_hi = 0;

/* Dedicated VA window for read-only file (PAK) mappings.
 *
 * Fact chain (tombstone_14 / tombstone_15 / crash log 16:43):
 *   PC 0x1004a2034 (str xzr, [x9]) reads x9 from [x19,#0x940]. Both tombstones
 *   report "memory near x9 (.../oh2-ios.pak)" with random compressed PAK bytes,
 *   i.e. the PhysX array pointer refers to a freed small heap block whose VA
 *   was later reused by an r-- PAK file mapping. Writing to it => SEGV_ACCERR.
 *
 * Keeping file mappings out of the anonymous/scudo heap band prevents this VA
 * reuse. 0x4000000000-0x5000000000 is 64 GiB of virtual space, far below the
 * 0x6d00000000-0x7000000000 heap band and well inside arm64 user VA. */
#define OH2_FILE_MAP_LO 0x4000000000ULL
#define OH2_FILE_MAP_HI 0x5000000000ULL

static void oh2_release_webview_reservation(void) {
    static int done = 0;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_RELAXED)) return;

    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (!strstr(line, "[anon:libwebview reservation]")) continue;
        unsigned long long a = 0, b = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &a, &b, perms) != 3) continue;
        if (strcmp(perms, "---p") != 0) continue;
        if (b <= a || (b - a) < 0x10000000ULL) continue; /* >= 256 MiB only */
        errno = 0;
        int rc = mprotect((void *)(uintptr_t)a, (size_t)(b - a), PROT_READ | PROT_WRITE);
        __android_log_print(ANDROID_LOG_INFO, "OH2_INIT",
                            "released WebView PROT_NONE reservation %p-%p rc=%d errno=%d",
                            (void *)(uintptr_t)a, (void *)(uintptr_t)b, rc, errno);
        if (rc == 0) { g_res_lo = (uintptr_t)a; g_res_hi = (uintptr_t)b; }
        break;
    }
    fclose(f);

    /* Tombstone_14/15 proved the stale PhysX array pointer lands on an r--
     * oh2-ios.pak file mapping that reused the VA of a freed small heap block.
     * Fix at the source: isolate all new file mappings into a dedicated VA
     * window (oh2_darwin_mmap_file_isolated) so PAK mappings can never take
     * over addresses from the anonymous/scudo heap band. */
    __android_log_print(ANDROID_LOG_INFO, "OH2_INIT",
                        "file-mapping isolation window %p-%p enabled",
                        (void *)(uintptr_t)OH2_FILE_MAP_LO,
                        (void *)(uintptr_t)OH2_FILE_MAP_HI);
}

/* ---------- Automatic crash fact logger (always on, async-signal-safe) ----------
 * Writes <bundle_root>/oh2_crash_log.txt on SIGSEGV/SIGBUS/SIGABRT/SIGFPE,
 * then restores SIG_DFL and re-raises so Android still produces a tombstone.
 * No trigger file, no rebuild needed to collect evidence for future crashes. */
static char g_crash_log_path[600] = "";

static void cbuf_str(char *b, size_t *off, size_t cap, const char *s) {
    while (*s && *off + 1 < cap) b[(*off)++] = *s++;
    b[*off] = '\0';
}
static void cbuf_hex(char *b, size_t *off, size_t cap, uint64_t v) {
    static const char h[] = "0123456789abcdef";
    char tmp[18];
    int n = 0;
    if (!v) tmp[n++] = '0';
    while (v) { tmp[n++] = h[v & 15]; v >>= 4; }
    cbuf_str(b, off, cap, "0x");
    while (n > 0) {
        if (*off + 1 >= cap) break;
        b[(*off)++] = tmp[--n];
    }
    b[*off] = '\0';
}
static void cbuf_dec(char *b, size_t *off, size_t cap, uint64_t v) {
    char tmp[24];
    int n = 0;
    if (!v) tmp[n++] = '0';
    while (v) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0) {
        if (*off + 1 >= cap) break;
        b[(*off)++] = tmp[--n];
    }
    b[*off] = '\0';
}

/* Async-signal-safe hex parse for "/proc/self/maps" line "start-end perms ...". */
static int cbuf_parse_vma(const char *s, uint64_t *a, uint64_t *b) {
    uint64_t x = 0;
    int n = 0, seen_dash = 0;
    while (*s) {
        int d = -1;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
        if (d >= 0) { x = (x << 4) | (uint64_t)d; ++n; ++s; continue; }
        if (*s == '-' && !seen_dash && n > 0) {
            *a = x; x = 0; n = 0; seen_dash = 1; ++s; continue;
        }
        if (seen_dash && *s == ' ' && n > 0) { *b = x; return 1; }
        return 0;
    }
    return 0;
}

/* Safe memory read from inside a signal handler: /proc/self/mem returns -1
 * for unmapped/unreadable addresses instead of raising another SIGSEGV. */
static int oh2_crash_read_mem(uintptr_t addr, uint64_t *out, int words) {
    int fd = open("/proc/self/mem", O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = pread(fd, out, (size_t)words * sizeof(uint64_t), (off_t)addr);
    close(fd);
    return n == (ssize_t)(words * sizeof(uint64_t));
}

/* Signal-safe VMA probe: fills perms (4 chars) and file_backed flag for addr. */
static int oh2_probe_vma(uintptr_t addr, char *perms, int *file_backed) {
    int fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0) return 0;
    char chunk[4096], line[512];
    size_t ml = 0;
    ssize_t nr;
    int found = 0;
    perms[0] = '\0';
    if (file_backed) *file_backed = 0;
    while (!found && (nr = read(fd, chunk, sizeof(chunk))) > 0) {
        for (ssize_t k = 0; k < nr; ++k) {
            char c = chunk[k];
            if (c == '\n') {
                line[ml] = '\0';
                ml = 0;
                uint64_t a = 0, b = 0;
                if (cbuf_parse_vma(line, &a, &b) && addr >= a && addr < b) {
                    const char *p = line;
                    while (*p && *p != '-') ++p;
                    if (*p == '-') ++p;
                    while (*p == ' ') ++p;
                    for (int i = 0; i < 4 && p[i] && p[i] != ' '; ++i) perms[i] = p[i];
                    perms[4] = '\0';
                    if (file_backed) {
                        const char *path = p;
                        while (*path && *path != ' ') ++path;
                        while (*path == ' ') ++path;
                        *file_backed = (*path == '/') ? 1 : 0;
                    }
                    found = 1;
                    break;
                }
            } else if (ml + 1 < sizeof(line)) {
                line[ml++] = c;
            } else {
                ml = 0;
            }
        }
    }
    close(fd);
    return found;
}

/* The ported iOS game stores a stale TArray data pointer in one fixed scene;
 * every observed crash is `str xzr, [x9]` writing 8 bytes to a non-writable
 * address (unmapped hole, PROT_NONE reservation, or r-- file map). Mapping a
 * private demand-zero RW page over only that dead address lets the store
 * complete without touching any live heap/page and keeps the game running.
 * File-backed VMAs are never overwritten or made writable. */
static int oh2_recover_unwritable_fault(uintptr_t fault, uint64_t pc,
                                        uintptr_t *out_page, uintptr_t *out_end,
                                        const char **out_action) {
    if (fault < 0x100000ULL) return 0;
    if (pc < 0x100000000ULL || pc >= 0x140000000ULL) return 0;

    char perms[5] = {0};
    int file_backed = 0;
    int exists = oh2_probe_vma(fault, perms, &file_backed);
    uintptr_t page = fault & ~0xfffULL;
    uintptr_t last = (fault + 8) & ~0xfffULL;
    if (last < page) last = page;
    if (exists) {
        if (perms[1] == 'w' || file_backed) return 0;
        size_t span = (last - page) + 0x1000ULL;
        errno = 0;
        int rc = mprotect((void *)page, span, PROT_READ | PROT_WRITE);
        if (rc != 0) return 0;
        *out_page = page;
        *out_end = page + span;
        *out_action = "mprotect_rw";
        return 1;
    }
    int mapped_any = 0;
    for (uintptr_t a = page; a <= last; a += 0x1000ULL) {
        void *q = mmap((void *)a, 0x1000ULL, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (q != MAP_FAILED) mapped_any = 1;
        else if (errno != EEXIST) break;
    }
    if (!mapped_any) return 0;
    *out_page = page;
    *out_end = last + 0x1000ULL;
    *out_action = "anon_zero_page";
    return 1;
}

static void oh2_crash_handler(int sig, siginfo_t *info, void *uctx) {
    uintptr_t fault = info ? (uintptr_t)info->si_addr : 0;
    ucontext_t *uc = (ucontext_t *)uctx;
    int fd = open(g_crash_log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size > (off_t)(512 * 1024)) {
            ftruncate(fd, 0);
        }
        char buf[4096];
        size_t off = 0;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);

        cbuf_str(buf, &off, sizeof(buf), "=== OH2 CRASH sec=");
        cbuf_dec(buf, &off, sizeof(buf), (uint64_t)ts.tv_sec);
        cbuf_str(buf, &off, sizeof(buf), " sig=");
        cbuf_dec(buf, &off, sizeof(buf), (uint64_t)sig);
        cbuf_str(buf, &off, sizeof(buf), " pid=");
        cbuf_dec(buf, &off, sizeof(buf), (uint64_t)getpid());
        cbuf_str(buf, &off, sizeof(buf), " tid=");
        cbuf_dec(buf, &off, sizeof(buf), (uint64_t)syscall(SYS_gettid));
        cbuf_str(buf, &off, sizeof(buf), " fault=");
        cbuf_hex(buf, &off, sizeof(buf), (uint64_t)fault);
        cbuf_str(buf, &off, sizeof(buf), " mod16=");
        cbuf_dec(buf, &off, sizeof(buf), (uint64_t)(fault & 0xf));
        cbuf_str(buf, &off, sizeof(buf), "\n");

        if (uc) {
            uint64_t *r = (uint64_t *)uc->uc_mcontext.regs;
            cbuf_str(buf, &off, sizeof(buf), "pc="); cbuf_hex(buf, &off, sizeof(buf), (uint64_t)uc->uc_mcontext.pc);
            cbuf_str(buf, &off, sizeof(buf), " lr="); cbuf_hex(buf, &off, sizeof(buf), r[30]);
            cbuf_str(buf, &off, sizeof(buf), " sp="); cbuf_hex(buf, &off, sizeof(buf), r[31]);
            cbuf_str(buf, &off, sizeof(buf), " x0="); cbuf_hex(buf, &off, sizeof(buf), r[0]);
            cbuf_str(buf, &off, sizeof(buf), " x9="); cbuf_hex(buf, &off, sizeof(buf), r[9]);
            cbuf_str(buf, &off, sizeof(buf), " x12="); cbuf_hex(buf, &off, sizeof(buf), r[12]);
            cbuf_str(buf, &off, sizeof(buf), " x13="); cbuf_hex(buf, &off, sizeof(buf), r[13]);
            cbuf_str(buf, &off, sizeof(buf), " x19="); cbuf_hex(buf, &off, sizeof(buf), r[19]);
            cbuf_str(buf, &off, sizeof(buf), " x20="); cbuf_hex(buf, &off, sizeof(buf), r[20]);
            cbuf_str(buf, &off, sizeof(buf), "\n");

            uint64_t words[2] = {0, 0};
            if (oh2_crash_read_mem((uintptr_t)r[0], words, 2)) {
                cbuf_str(buf, &off, sizeof(buf), "x0_mem=");
                cbuf_hex(buf, &off, sizeof(buf), words[0]);
                cbuf_str(buf, &off, sizeof(buf), ",");
                cbuf_hex(buf, &off, sizeof(buf), words[1]);
                cbuf_str(buf, &off, sizeof(buf), "\n");
            }
            if (oh2_crash_read_mem((uintptr_t)(r[19] + 0x940), words, 2)) {
                cbuf_str(buf, &off, sizeof(buf), "x19_940=");
                cbuf_hex(buf, &off, sizeof(buf), words[0]);
                cbuf_str(buf, &off, sizeof(buf), ",");
                cbuf_hex(buf, &off, sizeof(buf), words[1]);
                cbuf_str(buf, &off, sizeof(buf), "\n");
            }
        }
        cbuf_str(buf, &off, sizeof(buf), "reservation=");
        cbuf_hex(buf, &off, sizeof(buf), (uint64_t)g_res_lo);
        cbuf_str(buf, &off, sizeof(buf), "-");
        cbuf_hex(buf, &off, sizeof(buf), (uint64_t)g_res_hi);
        cbuf_str(buf, &off, sizeof(buf), " hit=");
        cbuf_dec(buf, &off, sizeof(buf), (fault >= g_res_lo && fault <= g_res_hi) ? 1 : 0);
        cbuf_str(buf, &off, sizeof(buf), "\n");

        /* Record the exact VMA containing the fault: an r-- oh2-ios.pak mapping
         * here proves a stale PhysX pointer hit a reused file-mapping address. */
        int mfd = open("/proc/self/maps", O_RDONLY);
        if (mfd >= 0) {
            char mline[512];
            size_t ml = 0;
            char mchunk[4096];
            ssize_t nr;
            int found = 0;
            while (!found && (nr = read(mfd, mchunk, sizeof(mchunk))) > 0) {
                for (ssize_t k = 0; k < nr; ++k) {
                    char c = mchunk[k];
                    if (c == '\n') {
                        mline[ml] = '\0';
                        ml = 0;
                        uint64_t a = 0, b = 0;
                        if (cbuf_parse_vma(mline, &a, &b) &&
                            (uint64_t)fault >= a && (uint64_t)fault < b) {
                            cbuf_str(buf, &off, sizeof(buf), "vma=");
                            cbuf_str(buf, &off, sizeof(buf), mline);
                            cbuf_str(buf, &off, sizeof(buf), "\n");
                            found = 1;
                            break;
                        }
                    } else if (ml + 1 < sizeof(mline)) {
                        mline[ml++] = c;
                    } else {
                        ml = 0;
                    }
                }
            }
            close(mfd);
        }

        /* Lock-free scan of the always-on allocation ring: which tracked block
         * owns fault / x0 / x9 / x19, plus the most recent allocation events. */
        uintptr_t probes[4] = {
            fault,
            uc ? (uintptr_t)uc->uc_mcontext.regs[0] : 0,
            uc ? (uintptr_t)uc->uc_mcontext.regs[9] : 0,
            uc ? (uintptr_t)uc->uc_mcontext.regs[19] : 0
        };
        const char *pnames[4] = { "fault", "x0", "x9", "x19" };
        for (int k = 0; k < 4; ++k) {
            if (!probes[k]) continue;
            for (uint32_t i = 0; i < OH2_VMEM_TRACK_MAX; ++i) {
                Oh2VmemTrack *t = &g_vmem_track[i];
                uintptr_t p = __atomic_load_n(&t->ptr, __ATOMIC_RELAXED);
                size_t len = __atomic_load_n(&t->len, __ATOMIC_RELAXED);
                if (!p || !len) continue;
                if (probes[k] >= p && probes[k] < p + len) {
                    cbuf_str(buf, &off, sizeof(buf), "owner_");
                    cbuf_str(buf, &off, sizeof(buf), pnames[k]);
                    cbuf_str(buf, &off, sizeof(buf), " ptr=");
                    cbuf_hex(buf, &off, sizeof(buf), (uint64_t)p);
                    cbuf_str(buf, &off, sizeof(buf), " len=");
                    cbuf_hex(buf, &off, sizeof(buf), (uint64_t)len);
                    cbuf_str(buf, &off, sizeof(buf), " kind=");
                    cbuf_str(buf, &off, sizeof(buf), t->kind);
                    cbuf_str(buf, &off, sizeof(buf), "\n");
                    break;
                }
                if (probes[k] == p + 1) {
                    cbuf_str(buf, &off, sizeof(buf), "owner_plus1_");
                    cbuf_str(buf, &off, sizeof(buf), pnames[k]);
                    cbuf_str(buf, &off, sizeof(buf), " ptr=");
                    cbuf_hex(buf, &off, sizeof(buf), (uint64_t)p);
                    cbuf_str(buf, &off, sizeof(buf), " len=");
                    cbuf_hex(buf, &off, sizeof(buf), (uint64_t)len);
                    cbuf_str(buf, &off, sizeof(buf), " kind=");
                    cbuf_str(buf, &off, sizeof(buf), t->kind);
                    cbuf_str(buf, &off, sizeof(buf), "\n");
                }
            }
        }
        uint32_t rpos = __atomic_load_n(&g_vmem_track_pos, __ATOMIC_RELAXED);
        for (int j = 1; j <= 12; ++j) {
            uint32_t idx = (rpos + OH2_VMEM_TRACK_MAX - (uint32_t)j) % OH2_VMEM_TRACK_MAX;
            Oh2VmemTrack *t = &g_vmem_track[idx];
            uintptr_t p = __atomic_load_n(&t->ptr, __ATOMIC_RELAXED);
            size_t len = __atomic_load_n(&t->len, __ATOMIC_RELAXED);
            if (!p || !len) continue;
            cbuf_str(buf, &off, sizeof(buf), "recent=");
            cbuf_str(buf, &off, sizeof(buf), t->kind);
            cbuf_str(buf, &off, sizeof(buf), " ptr=");
            cbuf_hex(buf, &off, sizeof(buf), (uint64_t)p);
            cbuf_str(buf, &off, sizeof(buf), " len=");
            cbuf_hex(buf, &off, sizeof(buf), (uint64_t)len);
            cbuf_str(buf, &off, sizeof(buf), "\n");
        }
        if (off > 0) {
            ssize_t w = write(fd, buf, off);
            (void)w;
        }
        close(fd);
    }
    if (sig == SIGSEGV && uc) {
        uintptr_t rpage = 0, rend = 0;
        const char *action = "";
        uint64_t pc = (uint64_t)uc->uc_mcontext.pc;
        if (oh2_recover_unwritable_fault(fault, pc, &rpage, &rend, &action)) {
            uint32_t n = ++g_recover_count;
            struct timespec rts;
            clock_gettime(CLOCK_REALTIME, &rts);
            char rbuf[512];
            size_t roff = 0;
            cbuf_str(rbuf, &roff, sizeof(rbuf), "=== OH2 RECOVER #");
            cbuf_dec(rbuf, &roff, sizeof(rbuf), n);
            cbuf_str(rbuf, &roff, sizeof(rbuf), " sec=");
            cbuf_dec(rbuf, &roff, sizeof(rbuf), (uint64_t)rts.tv_sec);
            cbuf_str(rbuf, &roff, sizeof(rbuf), " sig=11 fault=");
            cbuf_hex(rbuf, &roff, sizeof(rbuf), (uint64_t)fault);
            cbuf_str(rbuf, &roff, sizeof(rbuf), " mod16=");
            cbuf_dec(rbuf, &roff, sizeof(rbuf), (uint64_t)(fault & 0xf));
            cbuf_str(rbuf, &roff, sizeof(rbuf), " pc=");
            cbuf_hex(rbuf, &roff, sizeof(rbuf), pc);
            cbuf_str(rbuf, &roff, sizeof(rbuf), " lr=");
            cbuf_hex(rbuf, &roff, sizeof(rbuf), (uint64_t)uc->uc_mcontext.regs[30]);
            cbuf_str(rbuf, &roff, sizeof(rbuf), " x0=");
            cbuf_hex(rbuf, &roff, sizeof(rbuf), (uint64_t)uc->uc_mcontext.regs[0]);
            cbuf_str(rbuf, &roff, sizeof(rbuf), " x9=");
            cbuf_hex(rbuf, &roff, sizeof(rbuf), (uint64_t)uc->uc_mcontext.regs[9]);
            cbuf_str(rbuf, &roff, sizeof(rbuf), " action=");
            cbuf_str(rbuf, &roff, sizeof(rbuf), action);
            cbuf_str(rbuf, &roff, sizeof(rbuf), " page=");
            cbuf_hex(rbuf, &roff, sizeof(rbuf), (uint64_t)rpage);
            cbuf_str(rbuf, &roff, sizeof(rbuf), "-");
            cbuf_hex(rbuf, &roff, sizeof(rbuf), (uint64_t)rend);
            cbuf_str(rbuf, &roff, sizeof(rbuf), "\n");
            int lfd = open(g_crash_log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (lfd >= 0) {
                ssize_t w = write(lfd, rbuf, roff);
                (void)w;
                close(lfd);
            }
            __android_log_print(ANDROID_LOG_WARN, "OH2_RECOVER",
                                "#%u fault=%p pc=%p action=%s page=%p-%p",
                                n, (void *)fault, (void *)pc, action,
                                (void *)rpage, (void *)rend);
            return; /* retry the faulting store on the fresh RW page */
        }
    }
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, NULL);
    syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), sig);
    /* Return to let SIG_DFL deliver the pending fatal signal so Android's
     * debuggerd still writes a normal tombstone. */
}

static void oh2_install_crash_logger(void) {
    static int done = 0;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_RELAXED)) return;
    snprintf(g_crash_log_path, sizeof(g_crash_log_path), "%s/oh2_crash_log.txt", g_bundle_root);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = oh2_crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    __android_log_print(ANDROID_LOG_INFO, "OH2_INIT", "crash logger installed (%s)", g_crash_log_path);
}

void oh2_libc_wrapper_set_bundle_root(const char *root) {
    if (root && root[0]) {
        snprintf(g_bundle_root, sizeof(g_bundle_root), "%s", root);
        size_t len = strlen(g_bundle_root);
        while (len > 1 && g_bundle_root[len - 1] == '/') {
            g_bundle_root[--len] = '\0';
        }
    }
    oh2_release_webview_reservation();
    oh2_install_crash_logger();

    /* Always-on low-overhead memory event file: no trigger file or rebuild needed.
     * Logcat output stays opt-in via .oh2_vmem_log to avoid flooding the ring buffer. */
    char events_path[600];
    snprintf(events_path, sizeof(events_path), "%s/oh2_vmem_events.log", g_bundle_root);
    g_vmem_file_fd = open(events_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    __atomic_store_n(&g_vmem_log_enabled, g_vmem_file_fd >= 0 ? 1 : 0, __ATOMIC_RELAXED);

    char trigger[600];
    snprintf(trigger, sizeof(trigger), "%s/.oh2_vmem_log", g_bundle_root);
    FILE *fp = fopen(trigger, "rb");
    if (fp) {
        fclose(fp);
        __atomic_store_n(&g_vmem_logcat_enabled, 1, __ATOMIC_RELAXED);
    }
    __android_log_print(ANDROID_LOG_INFO, "OH2_INIT",
                        "memory event file=%s fd=%d logcat=%d", events_path, g_vmem_file_fd,
                        __atomic_load_n(&g_vmem_logcat_enabled, __ATOMIC_RELAXED));
}

const char *oh2_libc_wrapper_get_bundle_root(void) {
    return g_bundle_root;
}

static void resolve_case_insensitive_path(const char *candidate, char *out_buf, size_t out_sz) {
    if (!candidate || !out_buf || out_sz == 0) return;
    struct stat st;
    if (stat(candidate, &st) == 0 || candidate[0] != '/') {
        snprintf(out_buf, out_sz, "%s", candidate);
        return;
    }

    char cur[1024];
    cur[0] = '\0';

    const char *p = candidate;
    while (*p == '/') p++;

    while (*p) {
        const char *slash = strchr(p, '/');
        size_t comp_len = slash ? (size_t)(slash - p) : strlen(p);
        char comp[256];
        if (comp_len >= sizeof(comp)) comp_len = sizeof(comp) - 1;
        memcpy(comp, p, comp_len);
        comp[comp_len] = '\0';

        if (comp_len > 0 && strcmp(comp, ".") != 0) {
            char next_try[1024];
            snprintf(next_try, sizeof(next_try), "%s/%s", cur[0] ? cur : "", comp);
            if (stat(next_try, &st) == 0) {
                snprintf(cur, sizeof(cur), "%s", next_try);
            } else {
                const char *dir_path = cur[0] ? cur : "/";
                DIR *d = opendir(dir_path);
                int found = 0;
                if (d) {
                    struct dirent *ent;
                    while ((ent = readdir(d)) != NULL) {
                        if (strcasecmp(ent->d_name, comp) == 0) {
                            snprintf(cur, sizeof(cur), "%s/%s",
                                     strcmp(dir_path, "/") == 0 ? "" : dir_path,
                                     ent->d_name);
                            found = 1;
                            break;
                        }
                    }
                    closedir(d);
                }
                if (!found) {
                    snprintf(cur, sizeof(cur), "%s/%s", cur[0] ? cur : "", comp);
                }
            }
        }

        if (!slash) break;
        p = slash + 1;
        while (*p == '/') p++;
    }

    snprintf(out_buf, out_sz, "%s", cur[0] ? cur : candidate);
}

int oh2_libc_wrapper_translate_path(const char *darwin_path, char *out_buf, size_t out_sz) {
    if (!darwin_path || !out_buf || out_sz == 0) return -1;

    char rewritten[1024];
    const char *sub = NULL;

    if (strncmp(darwin_path, "@executable_path/", 17) == 0) {
        sub = darwin_path + 17;
    } else if (strcmp(darwin_path, "@executable_path") == 0) {
        sub = "";
    } else if (strncmp(darwin_path, "/data/local/tmp/OH2.app/", 24) == 0) {
        sub = darwin_path + 24;
    } else if (strcmp(darwin_path, "/data/local/tmp/OH2.app") == 0) {
        sub = "";
    } else if (strncmp(darwin_path, "/private/var/containers/Bundle/Application/", 43) == 0) {
        const char *after_uuid = strchr(darwin_path + 43, '/');
        if (after_uuid) {
            const char *after_app = strchr(after_uuid + 1, '/');
            sub = after_app ? (after_app + 1) : "";
        }
    } else if (strncmp(darwin_path, "/var/containers/Bundle/Application/", 35) == 0) {
        const char *after_uuid = strchr(darwin_path + 35, '/');
        if (after_uuid) {
            const char *after_app = strchr(after_uuid + 1, '/');
            sub = after_app ? (after_app + 1) : "";
        }
    } else if (strncmp(darwin_path, "/private/var/mobile/", 20) == 0) {
        sub = darwin_path + 20;
    } else if (strncmp(darwin_path, "/var/mobile/", 12) == 0) {
        sub = darwin_path + 12;
    }

    /* Handle UE4 relative ../../../ or ./cookeddata/... paths resolved under bundle root */
    if (!sub) {
        const char *rel = darwin_path;
        while (strncmp(rel, "../", 3) == 0) rel += 3;
        while (strncmp(rel, "./", 2) == 0) rel += 2;
        if (strncasecmp(rel, "OH2/", 4) == 0 || strncasecmp(rel, "Engine/", 7) == 0 ||
            strncasecmp(rel, "cookeddata/", 11) == 0) {
            if (strncasecmp(rel, "OH2/", 4) == 0 &&
                strncasecmp(rel + 4, "Saved/", 6) != 0 &&
                strncasecmp(rel + 4, "Content/", 8) == 0) {
                snprintf(rewritten, sizeof(rewritten), "%s/cookeddata/%s", g_bundle_root, rel);
            } else if (strncasecmp(rel, "cookeddata/", 11) == 0 ||
                       strncasecmp(rel, "Engine/", 7) == 0) {
                snprintf(rewritten, sizeof(rewritten), "%s/%s", g_bundle_root, rel);
            } else {
                snprintf(rewritten, sizeof(rewritten), "%s/%s", g_bundle_root, rel);
            }
            resolve_case_insensitive_path(rewritten, out_buf, out_sz);
            return 0;
        }
    }

    if (sub) {
        if (sub[0]) {
            snprintf(rewritten, sizeof(rewritten), "%s/%s", g_bundle_root, sub);
        } else {
            snprintf(rewritten, sizeof(rewritten), "%s", g_bundle_root);
        }
    } else {
        snprintf(rewritten, sizeof(rewritten), "%s", darwin_path);
    }

    resolve_case_insensitive_path(rewritten, out_buf, out_sz);

    /* Fallback: if <bundle_root>/<rel> does not exist (and isn't already under cookeddata/), check <bundle_root>/cookeddata/<rel> */
    struct stat st_chk;
    size_t root_len = strlen(g_bundle_root);
    if (stat(out_buf, &st_chk) != 0 &&
        strncmp(out_buf, g_bundle_root, root_len) == 0 &&
        out_buf[root_len] == '/' &&
        strncasecmp(out_buf + root_len + 1, "cookeddata/", 11) != 0 &&
        strncasecmp(out_buf + root_len + 1, "Documents/", 10) != 0 &&
        strncasecmp(out_buf + root_len + 1, "Library/", 8) != 0 &&
        strncasecmp(out_buf + root_len + 1, "tmp/", 4) != 0) {
        char cooked_try[1024];
        snprintf(cooked_try, sizeof(cooked_try), "%s/cookeddata/%s", g_bundle_root, out_buf + root_len + 1);
        char cooked_ci[1024];
        resolve_case_insensitive_path(cooked_try, cooked_ci, sizeof(cooked_ci));
        if (stat(cooked_ci, &st_chk) == 0) {
            snprintf(out_buf, out_sz, "%s", cooked_ci);
        }
    }

    static int g_path_trace_count = 0;
    if (g_path_trace_count < 60 &&
        (strstr(out_buf, "oh2") != NULL || strstr(out_buf, "OH2") != NULL ||
         strstr(out_buf, "pak") != NULL || strstr(out_buf, "cookeddata") != NULL)) {
        g_path_trace_count++;
        __android_log_print(ANDROID_LOG_INFO, "OH2_M2", "[IO_PATH] '%s' -> '%s'", darwin_path, out_buf);
    }
    return 0;
}

int oh2_translate_darwin_open_flags(int d_flags) {
    int l_flags = d_flags & O_ACCMODE;
    if (d_flags & 0x00000004) l_flags |= O_NONBLOCK;
    if (d_flags & 0x00000008) l_flags |= O_APPEND;
    if (d_flags & 0x00000080) l_flags |= O_SYNC;
    if (d_flags & 0x00000100) l_flags |= O_NOFOLLOW;
    if (d_flags & 0x00000200) l_flags |= O_CREAT;
    if (d_flags & 0x00000400) l_flags |= O_TRUNC;
    if (d_flags & 0x00000800) l_flags |= O_EXCL;
    if (d_flags & 0x00020000) l_flags |= O_NOCTTY;
    if (d_flags & 0x00100000) l_flags |= O_DIRECTORY;
    if (d_flags & 0x01000000) l_flags |= O_CLOEXEC;
    return l_flags;
}

static void ensure_parent_dirs(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0775);
            *p = '/';
        }
    }
}

int oh2_darwin_open_impl(const char *path, int d_flags, char *darwin_sp) {
    if (!path) {
        errno = EINVAL;
        oh2_sync_darwin_errno();
        return -1;
    }
    char translated[1024];
    oh2_libc_wrapper_translate_path(path, translated, sizeof(translated));

    int l_flags = oh2_translate_darwin_open_flags(d_flags);
    mode_t mode = 0666;
    if ((d_flags & 0x00000200) && darwin_sp) {
        mode = (mode_t)(*(uint64_t *)darwin_sp);
    }
    int fd = open(translated, l_flags, mode);
    if (fd < 0 && (l_flags & O_CREAT) && errno == ENOENT) {
        ensure_parent_dirs(translated);
        fd = open(translated, l_flags, mode);
    }
    if (fd < 0) {
        oh2_sync_darwin_errno();
        return -1;
    }
    oh2_pak_telemetry_track_fd_open(fd, translated);
    return fd;
}

int oh2_darwin_open_direct(const char *path, int d_flags, ...) {
    uint64_t mode_slot = 0666;
    if (d_flags & 0x00000200) {
        va_list ap;
        va_start(ap, d_flags);
        mode_slot = (uint64_t)(unsigned int)va_arg(ap, int);
        va_end(ap);
    }
    return oh2_darwin_open_impl(path, d_flags, (char *)&mode_slot);
}

FILE *oh2_darwin_fopen(const char *path, const char *mode) {
    if (!path || !mode) {
        errno = EINVAL;
        oh2_sync_darwin_errno();
        return NULL;
    }
    char translated[1024];
    oh2_libc_wrapper_translate_path(path, translated, sizeof(translated));
    FILE *fp = fopen(translated, mode);
    if (!fp && errno == ENOENT && (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+'))) {
        ensure_parent_dirs(translated);
        fp = fopen(translated, mode);
    }
    if (!fp) {
        oh2_sync_darwin_errno();
        return NULL;
    }
    oh2_pak_telemetry_track_fd_open(fileno(fp), translated);
    return fp;
}

size_t oh2_darwin_fread(void *ptr, size_t size, size_t nmemb, FILE *stream) {
    if (!stream) return 0;
    int fd = fileno(stream);
    long pos_before = ftell(stream);
    size_t n = fread(ptr, size, nmemb, stream);
    if (n > 0 && fd >= 0 && pos_before >= 0) {
        pthread_mutex_lock(&g_pak_io_lock);
        TrackedPakFd *tf = find_tracked_fd_locked(fd);
        if (tf) {
            uint64_t bytes = (uint64_t)n * (uint64_t)size;
            record_pak_span_locked((uint64_t)pos_before, bytes);
            tf->pos = (uint64_t)pos_before + bytes;
        }
        pthread_mutex_unlock(&g_pak_io_lock);
    }
    return n;
}

int oh2_darwin_fseek(FILE *stream, long offset, int whence) {
    int rc = fseek(stream, offset, whence);
    if (rc != 0) {
        oh2_sync_darwin_errno();
        return rc;
    }
    int fd = fileno(stream);
    if (fd >= 0) {
        long p = ftell(stream);
        if (p >= 0) {
            pthread_mutex_lock(&g_pak_io_lock);
            TrackedPakFd *tf = find_tracked_fd_locked(fd);
            if (tf) tf->pos = (uint64_t)p;
            pthread_mutex_unlock(&g_pak_io_lock);
        }
    }
    return 0;
}

int oh2_darwin_fclose(FILE *stream) {
    if (!stream) return EOF;
    int fd = fileno(stream);
    if (fd >= 0) oh2_pak_telemetry_track_fd_close(fd);
    int rc = fclose(stream);
    if (rc != 0) oh2_sync_darwin_errno();
    return rc;
}

int oh2_darwin_access(const char *path, int amode) {
    if (!path) {
        errno = EINVAL;
        oh2_sync_darwin_errno();
        return -1;
    }
    char translated[1024];
    oh2_libc_wrapper_translate_path(path, translated, sizeof(translated));
    int rc = access(translated, amode);
    if (rc < 0) oh2_sync_darwin_errno();
    return rc;
}

off_t oh2_darwin_lseek(int fd, off_t offset, int whence) {
    off_t rc = lseek(fd, offset, whence);
    if (rc == (off_t)-1) {
        oh2_sync_darwin_errno();
        return rc;
    }
    pthread_mutex_lock(&g_pak_io_lock);
    TrackedPakFd *tf = find_tracked_fd_locked(fd);
    if (tf) tf->pos = (uint64_t)rc;
    pthread_mutex_unlock(&g_pak_io_lock);
    return rc;
}

ssize_t oh2_darwin_read(int fd, void *buf, size_t count) {
    ssize_t n = read(fd, buf, count);
    if (n < 0) {
        oh2_sync_darwin_errno();
        return n;
    }
    if (n > 0) {
        pthread_mutex_lock(&g_pak_io_lock);
        TrackedPakFd *tf = find_tracked_fd_locked(fd);
        if (tf) {
            record_pak_span_locked(tf->pos, (uint64_t)n);
            tf->pos += (uint64_t)n;
        }
        pthread_mutex_unlock(&g_pak_io_lock);
    }
    return n;
}

ssize_t oh2_darwin_pread(int fd, void *buf, size_t count, off_t offset) {
    ssize_t n = pread(fd, buf, count, offset);
    if (n < 0) {
        oh2_sync_darwin_errno();
        return n;
    }
    if (n > 0 && offset >= 0) {
        pthread_mutex_lock(&g_pak_io_lock);
        TrackedPakFd *tf = find_tracked_fd_locked(fd);
        if (tf) {
            record_pak_span_locked((uint64_t)offset, (uint64_t)n);
        }
        pthread_mutex_unlock(&g_pak_io_lock);
    }
    return n;
}

int oh2_darwin_close(int fd) {
    oh2_pak_telemetry_track_fd_close(fd);
    int rc = close(fd);
    if (rc < 0) oh2_sync_darwin_errno();
    return rc;
}

int oh2_darwin_unlink(const char *path) {
    char translated[1024];
    oh2_libc_wrapper_translate_path(path, translated, sizeof(translated));
    int rc = unlink(translated);
    if (rc < 0) oh2_sync_darwin_errno();
    return rc;
}

int oh2_darwin_rename(const char *oldpath, const char *newpath) {
    char t1[1024], t2[1024];
    oh2_libc_wrapper_translate_path(oldpath, t1, sizeof(t1));
    oh2_libc_wrapper_translate_path(newpath, t2, sizeof(t2));
    int rc = rename(t1, t2);
    if (rc < 0) oh2_sync_darwin_errno();
    return rc;
}

int oh2_darwin_rmdir(const char *path) {
    char translated[1024];
    oh2_libc_wrapper_translate_path(path, translated, sizeof(translated));
    int rc = rmdir(translated);
    if (rc < 0) oh2_sync_darwin_errno();
    return rc;
}

int oh2_darwin_chmod(const char *path, uint16_t mode) {
    char translated[1024];
    oh2_libc_wrapper_translate_path(path, translated, sizeof(translated));
    int rc = chmod(translated, (mode_t)mode);
    if (rc < 0) oh2_sync_darwin_errno();
    return rc;
}

int oh2_darwin_utime(const char *path, const void *times) {
    char translated[1024];
    oh2_libc_wrapper_translate_path(path, translated, sizeof(translated));
    int rc = utime(translated, (const struct utimbuf *)times);
    if (rc < 0) oh2_sync_darwin_errno();
    return rc;
}

void *oh2_darwin_malloc(size_t size) {
    const size_t req_size = size;
    /* UE4 FMallocBinned::Realloc reads up to 0xe0 (224) bytes when promoted from _malloc; clamp floor. */
    if (size < 224) {
        size = 224;
    }
    void *p = NULL;
    if (size >= 0x4000ULL) {
        size_t align = (size >= 0x10000ULL && (size & 0x3fffULL) == 0) ? 0x10000ULL : 0x4000ULL;
        if (posix_memalign(&p, align, size) == 0 && p != NULL) {
            if (req_size >= 0x100ULL) oh2_vmem_log("MALLOC", p, req_size);
            return p;
        }
        p = NULL;
    }
    p = malloc(size ? size : 1);
    if (p && req_size >= 0x100ULL) oh2_vmem_log("MALLOC", p, req_size);
    return p;
}

void oh2_darwin_free(void *ptr) {
    if (ptr) oh2_vmem_log("FREE", ptr, 0);
    free(ptr);
}

static void *alloc_aligned_anon(size_t len, int prot, int linux_flags) {
    size_t map_len = (len > 0) ? ((len + 0xfffULL) & ~0xfffULL) : 4096ULL;
    const size_t align = 0x10000ULL;
    void *raw = mmap(NULL, map_len + align, prot, linux_flags, -1, 0);
    if (raw == MAP_FAILED) {
        return mmap(NULL, map_len, prot, linux_flags, -1, 0);
    }
    uintptr_t raw_addr = (uintptr_t)raw;
    uintptr_t aligned_addr = (raw_addr + (align - 1ULL)) & ~(align - 1ULL);
    size_t prefix = aligned_addr - raw_addr;
    size_t suffix = align - prefix;
    if (prefix > 0) munmap((void *)raw_addr, prefix);
    if (suffix > 0) munmap((void *)(aligned_addr + map_len), suffix);
    return (void *)aligned_addr;
}

void *oh2_darwin_mmap_file_isolated(void *addr, size_t len, int prot,
                                    int linux_flags, int fd, off_t offset) {
    /* Respect caller-specified fixed addresses. */
    if (addr != NULL || (linux_flags & MAP_FIXED) || (linux_flags & MAP_FIXED_NOREPLACE)) {
        return mmap(addr, len, prot, linux_flags, fd, offset);
    }
    size_t span = (len > 0) ? ((len + 0xfffULL) & ~0xfffULL) : 4096ULL;
    size_t step = (span + 0xffffULL) & ~0xffffULL; /* 64 KiB granularity */
    if (step < 0x10000ULL) step = 0x10000ULL;

    static uintptr_t cursor = OH2_FILE_MAP_LO;
    int last_errno = 0;
    for (int attempt = 0; attempt < 8192; ++attempt) {
        uintptr_t cand = __atomic_fetch_add(&cursor, step, __ATOMIC_RELAXED);
        if (cand < OH2_FILE_MAP_LO || cand + span > OH2_FILE_MAP_HI) break;
        void *p = mmap((void *)cand, len, prot,
                       linux_flags | MAP_FIXED_NOREPLACE, fd, offset);
        if (p != MAP_FAILED) {
            if (span >= 0x10000000ULL) {
                __android_log_print(ANDROID_LOG_INFO, "OH2_MAP",
                                    "isolated big file map len=0x%zx -> %p", len, p);
            }
            return p;
        }
        last_errno = errno;
        if (last_errno != EEXIST) break;
    }
    void *fallback = mmap(NULL, len, prot, linux_flags, fd, offset);
    __android_log_print(ANDROID_LOG_INFO, "OH2_MAP",
                        "fallback file map len=0x%zx addr=%p errno=%d -> %p",
                        len, addr, last_errno, fallback);
    return fallback;
}

void *oh2_darwin_mmap(void *addr, size_t len, int prot, int darwin_flags, int fd, off_t offset) {
    int linux_flags = 0;
    if (darwin_flags & 0x0001) linux_flags |= MAP_SHARED;
    if (darwin_flags & 0x0002) linux_flags |= MAP_PRIVATE;
    if (darwin_flags & 0x0010) linux_flags |= MAP_FIXED;

    if ((darwin_flags & 0x1000) || fd < 0 || ((uint32_t)fd >> 24) != 0) {
        linux_flags |= MAP_ANONYMOUS;
        if (!(linux_flags & (MAP_SHARED | MAP_PRIVATE))) linux_flags |= MAP_PRIVATE;
        if (addr == NULL && !(linux_flags & MAP_FIXED)) {
            void *p = alloc_aligned_anon(len, prot, linux_flags);
            if (p == MAP_FAILED) {
                oh2_sync_darwin_errno();
            } else if (len >= 0x1000ULL) {
                oh2_vmem_log("MMAP", p, len);
            }
            return p;
        }
        void *p = mmap(addr, len ? len : 4096, prot, linux_flags, -1, 0);
        if (p == MAP_FAILED) {
            oh2_sync_darwin_errno();
        } else if (len >= 0x1000ULL) {
            oh2_vmem_log("MMAP", p, len);
        }
        return p;
    }

    if (!(linux_flags & (MAP_SHARED | MAP_PRIVATE))) linux_flags |= MAP_PRIVATE;
    void *p = oh2_darwin_mmap_file_isolated(addr, len, prot, linux_flags, fd, offset);
    if (p == MAP_FAILED) {
        oh2_sync_darwin_errno();
        return p;
    }
    if (offset >= 0) {
        oh2_pak_telemetry_record_mmap(fd, (uint64_t)offset, len);
    }
    return p;
}
