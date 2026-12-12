// SPDX-License-Identifier: MIT
#include "syscall_log.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

namespace xlt
{

namespace
{

constexpr const char *kDefaultPath = "/tmp/xlt-syscalls.log";

/* Steady clock without pulling <chrono> into the signal-safe path. */
uint64_t now_ns()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

struct NumCount {
    uint64_t num;
    uint64_t count;
};

/* Fixed-size sortable table for the summary; unknown/further syscall numbers are folded into the
 * "other" line, which is plenty for a startup trace. */
struct Summary {
    static constexpr unsigned kSlots = 1024;
    NumCount slots[kSlots] = {};
    unsigned used = 0;
    uint64_t total = 0;
    uint64_t matched = 0;
    uint64_t other = 0;

    void add(uint64_t num)
    {
        ++total;
        for (unsigned i = 0; i < used; i++) {
            if (slots[i].num == num) {
                ++slots[i].count;
                return;
            }
        }
        if (used < kSlots) {
            slots[used].num = num;
            slots[used].count = 1;
            used++;
        } else {
            ++other;
        }
    }

    void sort()
    {
        std::sort(slots, slots + used, [](const NumCount &a, const NumCount &b) {
            return a.count != b.count ? a.count > b.count : a.num < b.num;
        });
    }
};

/* Write a whole buffer with retries on EINTR. Used from the signal path, so no stdio. */
void write_all(int fd, const char *buf, size_t len)
{
    while (len != 0) {
        ssize_t n = ::write(fd, buf, len);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            return;
        }
        buf += n;
        len -= static_cast<size_t>(n);
    }
}

/* A line buffer reused for both the file and the stderr summary. */
struct Out {
    int fd;
    char buf[1 << 16];
    size_t used = 0;

    explicit Out(int f) : fd(f) {}
    ~Out() { flush(); }

    void flush()
    {
        if (used != 0) {
            write_all(fd, buf, used);
            used = 0;
        }
    }

    void put(const char *s, size_t n)
    {
        if (n >= sizeof(buf)) {
            flush();
            write_all(fd, s, n);
            return;
        }
        if (used + n > sizeof(buf))
            flush();
        std::memcpy(buf + used, s, n);
        used += n;
    }

    void puts(const char *s) { put(s, std::strlen(s)); }
};

void signal_handler(int sig)
{
    SyscallLog::instance().dump("signal");
    _exit(128 + sig);
}

} // namespace

SyscallLog &SyscallLog::instance()
{
    static SyscallLog log;
    return log;
}

SyscallLog::SyscallLog()
{
    const char *env = std::getenv("XLT_SYSCALL_LOG");
    enabled_ = env != nullptr && env[0] != '\0' && std::strcmp(env, "0") != 0;
    if (!enabled_)
        return;
    const char *path = std::getenv("XLT_SYSCALL_LOG_FILE");
    path_ = (path != nullptr && path[0] != '\0') ? path : kDefaultPath;
    start_ns_ = now_ns();
    std::fprintf(stderr, "xlt: SYSCALL log enabled path=%s\n", path_);
    std::fflush(stderr);
    ring_ = static_cast<SyscallRec *>(std::calloc(kCapacity, sizeof(SyscallRec)));
    if (ring_ == nullptr) {
        enabled_ = false;
        return;
    }
    std::atexit([]() { SyscallLog::instance().dump("exit"); });
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND; /* chain to the previous disposition on a second signal */
    for (int sig : {SIGTERM, SIGINT, SIGQUIT})
        sigaction(sig, &sa, nullptr);
}

void SyscallLog::entry(uint32_t cpu, uint64_t svc_pc, uint64_t ret_pc, uint32_t imm,
                       const uint64_t *x)
{
    if (!enabled_)
        return;
    if (head_ == 0) {
        std::fprintf(stderr,
                     "xlt: SYSCALL first svc cpu=%u pc=0x%llx num8=0x%llx num16=0x%llx "
                     "a0=0x%llx estack=0x%llx\n",
                     cpu, (unsigned long long)svc_pc, (unsigned long long)x[8],
                     (unsigned long long)x[16], (unsigned long long)x[0],
                     (unsigned long long)svc_pc);
        std::fflush(stderr);
    }
    const size_t slot = head_ % kCapacity;
    SyscallRec &rec = ring_[slot];
    std::memset(&rec, 0, sizeof(rec));
    rec.idx = head_ + 1;
    rec.vt = now_ns();
    rec.svc_pc = svc_pc;
    rec.ret_pc = ret_pc;
    rec.x8 = x[8];
    rec.x16 = x[16];
    rec.a0 = x[0];
    rec.a1 = x[1];
    rec.a2 = x[2];
    rec.a3 = x[3];
    rec.cpu = cpu;
    rec.imm = imm;
    ++head_;
    count_ = std::min(head_, kCapacity);
    if (cpu < kMaxCpus) {
        Pending *p = pending_[cpu];
        unsigned &n = pending_count_[cpu];
        if (n == kPendingPerCpu) {
            /* Drop the oldest so a leaked pair (e.g. a thread switch that never ERETs) cannot
             * wedge the tracer. */
            std::memmove(p, p + 1, sizeof(Pending) * (kPendingPerCpu - 1));
            --n;
        }
        p[n].ret_pc = ret_pc;
        p[n].slot = slot;
        p[n].valid = true;
        ++n;
    }
}

void SyscallLog::ret_to_el0(uint32_t cpu, uint64_t x0, uint64_t elr)
{
    if (!enabled_ || cpu >= kMaxCpus)
        return;
    Pending *p = pending_[cpu];
    unsigned &n = pending_count_[cpu];
    for (unsigned i = n; i > 0; i--) {
        if (!p[i - 1].valid || p[i - 1].ret_pc != elr)
            continue;
        SyscallRec &rec = ring_[p[i - 1].slot % kCapacity];
        if (rec.idx != 0 && rec.matched == 0) {
            rec.ret = x0;
            rec.ret_vt = now_ns();
            rec.matched = 1;
        }
        std::memmove(p + i - 1, p + i, sizeof(Pending) * (n - i));
        --n;
        return;
    }
}

void SyscallLog::dump(const char *why)
{
    if (!enabled_ || dumped_)
        return;
    dumped_ = true;

    Summary sum;
    const size_t live = count_;
    const size_t first = head_ > kCapacity ? head_ - kCapacity : 0;

    int fd = ::open(path_, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        Out out(fd);
        char line[256];
        int n = std::snprintf(line, sizeof(line),
                              "# xlt syscall log v1 why=%s total=%llu ring=%llu\n"
                              "# idx,cpu,vt_ns,svc_pc,x8,x16,a0,a1,a2,a3,ret,ret_vt_ns,imm,matched\n",
                              why ? why : "?", (unsigned long long)head_,
                              (unsigned long long)live);
        out.put(line, static_cast<size_t>(n));
        for (size_t i = 0; i < live; i++) {
            const SyscallRec &r = ring_[(first + i) % kCapacity];
            n = std::snprintf(line, sizeof(line),
                              "%llu,%u,%llu,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,"
                              "0x%llx,%llu,0x%x,%u\n",
                              (unsigned long long)r.idx, r.cpu, (unsigned long long)r.vt,
                              (unsigned long long)r.svc_pc, (unsigned long long)r.x8,
                              (unsigned long long)r.x16, (unsigned long long)r.a0,
                              (unsigned long long)r.a1, (unsigned long long)r.a2,
                              (unsigned long long)r.a3, (unsigned long long)r.ret,
                              (unsigned long long)r.ret_vt, r.imm, r.matched);
            out.put(line, static_cast<size_t>(n));
            sum.add(r.x16);
            if (r.matched)
                ++sum.matched;
        }
        out.flush();
        ::close(fd);
    }

    if (::isatty(STDERR_FILENO) || std::getenv("XLT_SYSCALL_LOG_QUIET") == nullptr) {
        sum.sort();
        Out err(STDERR_FILENO);
        char line[256];
        int n = std::snprintf(line, sizeof(line),
                              "xlt: SYSCALL dump why=%s file=%s total=%llu matched=%llu\n",
                              why ? why : "?", path_, (unsigned long long)sum.total,
                              (unsigned long long)sum.matched);
        err.put(line, static_cast<size_t>(n));
        const unsigned show = std::min<unsigned>(sum.used, 24);
        for (unsigned i = 0; i < show; i++) {
            const char *name = syscall_name(sum.slots[i].num);
            n = std::snprintf(line, sizeof(line), "xlt:   syscall x16=%llu %-24s count=%llu\n",
                              (unsigned long long)sum.slots[i].num, name,
                              (unsigned long long)sum.slots[i].count);
            err.put(line, static_cast<size_t>(n));
        }
        if (sum.other != 0) {
            n = std::snprintf(line, sizeof(line), "xlt:   other=%llu\n",
                              (unsigned long long)sum.other);
            err.put(line, static_cast<size_t>(n));
        }
        err.flush();
    }
}

const char *syscall_name(uint64_t num)
{
    switch (num) {
    case 0:
        return "syscall";
    case 1:
        return "exit";
    case 2:
        return "fork";
    case 3:
        return "read";
    case 4:
        return "write";
    case 5:
        return "open";
    case 6:
        return "close";
    case 7:
        return "wait4";
    case 9:
        return "link";
    case 10:
        return "unlink";
    case 12:
        return "chdir";
    case 13:
        return "fchdir";
    case 23:
        return "setuid";
    case 24:
        return "getuid";
    case 25:
        return "geteuid";
    case 26:
        return "ptrace";
    case 27:
        return "recvmsg";
    case 28:
        return "sendmsg";
    case 33:
        return "access";
    case 37:
        return "kill";
    case 39:
        return "getppid";
    case 46:
        return "sigaction";
    case 48:
        return "sigprocmask";
    case 49:
        return "sigpending";
    case 53:
        return "sigaltstack";
    case 54:
        return "ioctl";
    case 73:
        return "munmap";
    case 74:
        return "mprotect";
    case 75:
        return "madvise";
    case 78:
        return "mincore";
    case 92:
        return "fcntl";
    case 97:
        return "socket";
    case 100:
        return "gettimeofday";
    case 116:
        return "gettimeofday?";
    case 117:
        return "getrusage";
    case 133:
        return "mprotect?";
    case 147:
        return "setsid";
    case 151:
        return "gettid";
    case 169:
        return "csrctl";
    case 173:
        return "issetugid";
    case 176:
        return "getaudit";
    case 190:
        return "proc_info";
    case 197:
        return "mmap";
    case 199:
        return "lseek";
    case 200:
        return "lseek?";
    case 202:
        return "sysctl";
    case 203:
        return "mlock";
    case 204:
        return "munlock";
    case 216:
        return "getdirentries";
    case 220:
        return "open_dprotected_np";
    case 221:
        return "getattrlist";
    case 222:
        return "setattrlist";
    case 230:
        return "getxattr";
    case 231:
        return "fgetxattr";
    case 237:
        return "stat64";
    case 238:
        return "fstat64";
    case 239:
        return "lstat64";
    case 240:
        return "stat64?";
    case 266:
        return "shm_open";
    case 286:
        return "sigaction?";
    case 294:
        return "shared_region_check_np";
    case 295:
        return "shared_region_map_np";
    case 296:
        return "shared_region_map_and_slide_np";
    case 297:
        return "shared_region_map_and_slide_2_np";
    case 327:
        return "issetugid?";
    case 336:
        return "proc_info?";
    case 344:
        return "getentropy";
    case 366:
        return "openat";
    case 367:
        return "openat?";
    case 368:
        return "fstatat";
    case 463:
        return "openat";
    case 464:
        return "openat_nocancel";
    case 465:
        return "openat?";
    case 466:
        return "renameat";
    case 470:
        return "faccessat";
    case 480:
        return "faccessat?";
    case 481:
        return "fstatat?";
    case 493:
        return "shared_region_check_np?";
    default:
        return "";
    }
}

} // namespace xlt
