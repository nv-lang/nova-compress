/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "decode_process.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
typedef CRITICAL_SECTION Mutex;
static void init(Mutex* m) { InitializeCriticalSection(m); }
static void lock(Mutex* m) { EnterCriticalSection(m); }
static void unlock(Mutex* m) { LeaveCriticalSection(m); }
static void destroy(Mutex* m) { DeleteCriticalSection(m); }
#else
#include <pthread.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <fcntl.h>
typedef pthread_mutex_t Mutex;
static void init(Mutex* m) { pthread_mutex_init(m, NULL); }
static void lock(Mutex* m) { pthread_mutex_lock(m); }
static void unlock(Mutex* m) { pthread_mutex_unlock(m); }
static void destroy(Mutex* m) { pthread_mutex_destroy(m); }
#endif

typedef struct Cancel {
    Mutex mu;
    int refs, requested, used, entered, reaped;
    intptr_t pid;
    /* Deadline SHORTENING (ms, <= 0) for deterministic probes: subtracted from
     * every guard's absolute deadline by reason_locked. Set ONLY via the raw
     * probe entry (decode_cancel_shift_deadline_raw) after the worker
     * handshake — lets a test expire the deadline mid-flight without racing
     * the machine speed. The entry accepts ONLY negative ms (positive is a
     * no-op) and the accumulated shift can never make a deadline later than
     * its original value — a raw-handle holder cannot weaken the time limit. */
    intptr_t shift;
} Cancel;
typedef struct Guard {
    Cancel* token;
    intptr_t deadline;
    int stop, committed, reason;
#ifdef _WIN32
    HANDLE process, job, thread;
#else
    pid_t pid;
    pthread_t thread;
#endif
} Guard;

intptr_t compress_decode_clock_ms(void) {
#ifdef _WIN32
    return (intptr_t)GetTickCount64();
#else
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    return (intptr_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
#endif
}
intptr_t compress_decode_cancel_new(void) {
    Cancel* c = (Cancel*)calloc(1, sizeof *c);
    if (!c) return 0;
    init(&c->mu); c->refs = 1;
    return (intptr_t)c;
}
void compress_decode_cancel_request(intptr_t h) {
    Cancel* c = (Cancel*)h;
    if (!c) return;
    lock(&c->mu); c->requested = 1; unlock(&c->mu);
}
void compress_decode_cancel_free(intptr_t h) {
    Cancel* c = (Cancel*)h;
    if (!c) return;
    lock(&c->mu); int last = --c->refs == 0; unlock(&c->mu);
    if (last) { destroy(&c->mu); free(c); }
}
#define GETTER(name, field) \
intptr_t name(intptr_t h) { Cancel* c = (Cancel*)h; if (!c) return 0; \
    lock(&c->mu); intptr_t v = c->field; unlock(&c->mu); return v; }
GETTER(compress_decode_cancelled, requested)
GETTER(compress_decode_entered, entered)
GETTER(compress_decode_reaped, reaped)
/* Raw probe entry (decode_cancel_shift_deadline_raw): shift every guard's
 * deadline by `ms`. Deterministic in-flight-timeout coverage: called strictly
 * after the handshake-entered flag, so the timeout fires after the handshake
 * regardless of machine speed. reason 2 (DecodeTimedOut) is reported as usual. */
void compress_decode_shift_deadline(intptr_t h, intptr_t ms) {
    Cancel* c = (Cancel*)h; if (!c) return;
    /* Shortening ONLY: positive ms is a no-op, so a raw-handle holder can
     * expire a deadline sooner but can NEVER extend it — the shift cannot
     * push a deadline later than its original value (sum stays <= 0). */
    if (ms >= 0) return;
    lock(&c->mu); c->shift += ms; unlock(&c->mu);
}
GETTER(compress_decode_pid, pid)
void compress_decode_mark_entered(intptr_t h) {
    Cancel* c = (Cancel*)h; lock(&c->mu); c->entered = 1; unlock(&c->mu);
}
void compress_decode_mark_reaped(intptr_t h) {
    Cancel* c = (Cancel*)h; lock(&c->mu); c->reaped = 1; unlock(&c->mu);
}
static int reason_locked(Guard* g) {
    if (!g->reason && !g->committed) {
        if (g->token->requested) g->reason = 1;
        else if (compress_decode_clock_ms() >= g->deadline + g->token->shift) g->reason = 2;
    }
    return g->reason;
}
static void kill_owned(Guard* g) {
#ifdef _WIN32
    TerminateJobObject(g->job, 124);
#else
    /* The Proc owner retains/reaps the leader: no PID reuse until wait(). */
    kill(-g->pid, SIGKILL);
#endif
}
#ifdef _WIN32
static DWORD WINAPI watchdog(void* p)
#else
static void* watchdog(void* p)
#endif
{
    Guard* g = (Guard*)p;
    for (;;) {
        lock(&g->token->mu);
        int stop = g->stop, reason = reason_locked(g);
        if (!stop && reason && !g->token->reaped) kill_owned(g);
        unlock(&g->token->mu);
        if (stop) break;
#ifdef _WIN32
        Sleep(2);
#else
        struct timespec d = {0, 2000000}; nanosleep(&d, NULL);
#endif
    }
    return 0;
}

intptr_t compress_decode_guard_new(intptr_t pid, intptr_t memory, intptr_t cpu,
                                   intptr_t deadline, intptr_t h) {
    Cancel* c = (Cancel*)h;
    if (!c || pid <= 0 || memory <= 0 || cpu <= 0 || deadline <= 0) return 0;
    Guard* g = (Guard*)calloc(1, sizeof *g);
    if (!g) return 0;
    g->token = c; g->deadline = deadline;
#ifdef _WIN32
    g->process = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE |
                             PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, (DWORD)pid);
    g->job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    memset(&li, 0, sizeof li);
    /* No descendants are permitted. No silent single-process fallback. */
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
        JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_MEMORY |
        JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_PROCESS_TIME;
    li.ProcessMemoryLimit = li.JobMemoryLimit = (SIZE_T)memory;
    li.BasicLimitInformation.ActiveProcessLimit = 1;
    li.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart = (LONGLONG)cpu * 10000000;
    if (!g->process || !g->job ||
        !SetInformationJobObject(g->job, JobObjectExtendedLimitInformation, &li, sizeof li) ||
        !AssignProcessToJobObject(g->job, g->process)) {
        if (g->job) CloseHandle(g->job);
        if (g->process) CloseHandle(g->process);
        free(g); return 0;
    }
#else
#if defined(__linux__)
    /* Limit BEFORE sending any encoded bytes. Worker repeats the limits before malloc.
     * [M-owned-decode-linux-rlimit-as] RLIMIT_AS caps VIRTUAL address space, and
     * nova_rt (fiber arena) + libgc RESERVE VA well above process heap (measured:
     * >= 4 GiB with the compact arena env set by the parent). Add the reserve as
     * headroom; heap oversubscription beyond memory + reserve still fails DEFINITELY
     * (malloc failure / kernel OOM -> nonzero exit) — fail-closed, never partial
     * success. On Windows the job object caps COMMITTED memory exactly. */
    struct rlimit mem = {(rlim_t)memory + ((rlim_t)4 << 30), (rlim_t)memory + ((rlim_t)4 << 30)};
    struct rlimit cp = {(rlim_t)cpu, (rlim_t)cpu};
    struct rlimit core = {0, 0};
    g->pid = (pid_t)pid;
    if (getpgid(g->pid) != g->pid || prlimit(g->pid, RLIMIT_AS, &mem, NULL) ||
        prlimit(g->pid, RLIMIT_CPU, &cp, NULL) || prlimit(g->pid, RLIMIT_CORE, &core, NULL)) {
        free(g); return 0;
    }
#else
    free(g); return 0; /* Not claimed without a pre-input resource-limit implementation. */
#endif
#endif
    lock(&c->mu);
    if (c->used) {
        unlock(&c->mu);
#ifdef _WIN32
        CloseHandle(g->job); CloseHandle(g->process);
#endif
        free(g); return 0;
    }
    c->used = 1; c->refs++; c->pid = pid;
    unlock(&c->mu);
#ifdef _WIN32
    g->thread = CreateThread(NULL, 0, watchdog, g, 0, NULL);
    int failed = !g->thread;
#else
    int failed = pthread_create(&g->thread, NULL, watchdog, g);
#endif
    if (failed) {
        kill_owned(g);
#ifdef _WIN32
        CloseHandle(g->job); CloseHandle(g->process);
#endif
        compress_decode_cancel_free(h); free(g); return 0;
    }
    return (intptr_t)g;
}
intptr_t compress_decode_guard_commit(intptr_t h) {
    Guard* g = (Guard*)h;
    lock(&g->token->mu);
    int reason = reason_locked(g);
    if (!reason) g->committed = 1;
    unlock(&g->token->mu);
    return reason;
}
void compress_decode_guard_free(intptr_t h) {
    Guard* g = (Guard*)h;
    if (!g) return;
    lock(&g->token->mu);
    g->stop = 1;
    if (!g->committed && !g->token->reaped) kill_owned(g);
    unlock(&g->token->mu);
    /* The join holds no mutex. After stop is published, the watchdog only
     * has to finish its current iteration (at most one polling sleep). It
     * does not wait for the worker process or for Nova cancellation. */
#ifdef _WIN32
    WaitForSingleObject(g->thread, INFINITE);
    CloseHandle(g->thread);
    CloseHandle(g->job); CloseHandle(g->process);
#else
    pthread_join(g->thread, NULL);
#endif
    compress_decode_cancel_free((intptr_t)g->token); free(g);
}

/* Pin executable throughout verification + spawn. Windows disallows write/delete.
 * On Linux an administrator-owned immutable deployment path is REQUIRED: Proc.start
 * is path-based, not fexecve. Do not use a writable/attacker-controlled worker path. */
intptr_t compress_decode_pin(const uint8_t* path, intptr_t len) {
    if (!path || len <= 0 || len > 32767 || memchr(path, 0, (size_t)len)) return 0;
#ifdef _WIN32
    wchar_t* w = (wchar_t*)calloc((size_t)len + 1, sizeof(wchar_t));
    if (!w) return 0;
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)path, (int)len, w, (int)len)) {
        free(w); return 0;
    }
    HANDLE f = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    free(w);
    if (f == INVALID_HANDLE_VALUE) return 0;
    int fd = _open_osfhandle((intptr_t)f, _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) { CloseHandle(f); return 0; }
    FILE* s = _fdopen(fd, "rb");
    if (!s) { _close(fd); return 0; }
#else
    char* p = (char*)calloc((size_t)len + 1, 1);
    if (!p) return 0;
    memcpy(p, path, (size_t)len);
    int fd = open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    free(p);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (st.st_mode & 0022)) { close(fd); return 0; }
    FILE* s = fdopen(fd, "rb");
    if (!s) { close(fd); return 0; }
#endif
    return (intptr_t)s;
}
intptr_t compress_decode_pin_read(intptr_t h, uint8_t* out, intptr_t len) {
    if (!h || len < 0) return -1;
    size_t n = fread(out, 1, (size_t)len, (FILE*)h);
    return ferror((FILE*)h) ? -1 : (intptr_t)n;
}
void compress_decode_pin_free(intptr_t h) { if (h) fclose((FILE*)h); }
intptr_t compress_worker_io_init(void) {
#ifdef _WIN32
    return _setmode(0, _O_BINARY) < 0 || _setmode(1, _O_BINARY) < 0 ? -1 : 0;
#else
    signal(SIGPIPE, SIG_IGN); return 0;
#endif
}
intptr_t compress_worker_read(uint8_t* out, intptr_t len) {
    if (len < 0 || len > 65536) return -1;
#ifdef _WIN32
    return _read(0, out, (unsigned)len);
#else
    ssize_t n; do { n = read(0, out, (size_t)len); } while (n < 0 && errno == EINTR); return n;
#endif
}
intptr_t compress_worker_write(const uint8_t* data, intptr_t len) {
    if (len < 0 || len > 65536) return -1;
#ifdef _WIN32
    return _write(1, data, (unsigned)len);
#else
    ssize_t n; do { n = write(1, data, (size_t)len); } while (n < 0 && errno == EINTR); return n;
#endif
}
intptr_t compress_worker_limits(intptr_t memory, intptr_t cpu) {
    if (memory <= 0 || cpu <= 0) return -1;
#ifdef _WIN32
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    if (!QueryInformationJobObject(NULL, JobObjectExtendedLimitInformation, &li, sizeof li, NULL)) return -1;
    /* The parent-installed nested job must have the requested limits. */
    if (!(li.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_PROCESS_MEMORY) ||
        li.ProcessMemoryLimit > (SIZE_T)memory || !li.ProcessMemoryLimit ||
        li.BasicLimitInformation.ActiveProcessLimit != 1) return -1;
    return 0;
#else
    /* Same VA headroom as the parent guard (see guard_new): the arena+libgc
     * reservations must fit, or a correct worker would abort on startup. */
    struct rlimit m = {(rlim_t)memory + ((rlim_t)4 << 30), (rlim_t)memory + ((rlim_t)4 << 30)};
    struct rlimit c = {(rlim_t)cpu, (rlim_t)cpu};
    struct rlimit zero = {0, 0}, files = {64, 64};
    return setrlimit(RLIMIT_AS, &m) || setrlimit(RLIMIT_CPU, &c) ||
           setrlimit(RLIMIT_CORE, &zero) || setrlimit(RLIMIT_NOFILE, &files) ? -1 : 0;
#endif
}
void compress_worker_exit(intptr_t code) {
#ifdef _WIN32
    _exit((int)code);
#else
    _exit((int)code);
#endif
}
