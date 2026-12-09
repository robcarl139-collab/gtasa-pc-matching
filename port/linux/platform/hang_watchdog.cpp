// The hang watchdog (#4843): a thread that notices the main thread has made no progress (no turn of the main loop,
// no frame shown) for $GTASA_PORT_HANG_SECONDS (10 by default; 0: only on demand), and writes a report once: every
// thread's backtrace, symbolised from the exe's symbols file (gta_sa.symbols.txt, #4750), what each thread is waiting
// on, and the game's state, to stderr and to hang-<date>-<time>.txt in the user's folder. SIGQUIT or SIGUSR1 asks for
// the same report at any time (`kill -QUIT <pid>`); the game goes on after either.
//
// The backtraces: the watchdog sends each thread a signal whose handler takes its own backtrace (glibc's backtrace(),
// on the unwind tables), so a thread blocked in a wait answers and goes back to it. A thread that blocks every signal
// (the drivers' and OpenAL Soft's own threads may) has none; its system call, from /proc, still says where it waits.
// What a thread waits on: the port's own waits say it (PortWaitNote: the render queue's flush and finish, its sleep,
// the swap, the CD stream, Win32's semaphores and threads, a suspended thread), and a thread in a futex wait whose
// address is a glibc mutex's has that mutex's owner named (glibc keeps the owner's thread id in the mutex).
#include "platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

namespace {

// ---- what each thread waits on (PortWaitNote) ----

struct WaitRecord
{
    WaitRecord *next;
    int tid;
    const char *volatile what;  // NULL: not in one of the port's waits
    const void *volatile object;
    volatile unsigned long long since;
};

WaitRecord *volatile records;
__thread WaitRecord *ownRecord;

int CurrentTid() { return (int)syscall(SYS_gettid); }

// ---- the main thread's progress, and the watchdog ----

volatile unsigned long long lastBeat;
volatile unsigned beats;
volatile int userWaits;  // PortHangWaitForUser's: the main thread waits for the user, which isn't a hang
int mainTid;
unsigned long long hangNs;
void (*describeGame)(char *text, unsigned size);
sem_t wake;
volatile sig_atomic_t demanded;
bool started;
static bool watchdogStopping;
static bool watchdogJoinable;
static pthread_t watchdogThread;
static struct sigaction oldCapture, oldQuit, oldUsr1;

// ---- the backtraces, each taken by its thread in the signal's handler ----

const int MAX_FRAMES = 48;
struct Capture
{
    volatile int tid;
    void *frames[MAX_FRAMES];
    volatile int count;  // -1 until the thread answered
};
Capture capture;
int captureSignal;

void CaptureHandler(int)
{
    int saved = errno;
    if (__atomic_load_n(&capture.tid, __ATOMIC_ACQUIRE) == CurrentTid()) {
        int count = backtrace(capture.frames, MAX_FRAMES);
        __atomic_store_n(&capture.count, count, __ATOMIC_RELEASE);
    }
    errno = saved;
}

void DemandHandler(int)
{
    int saved = errno;
    demanded = 1;
    sem_post(&wake);
    errno = saved;
}

// ---- symbols: the exe's from its symbols file, a library's from dladdr ----

struct Symbol
{
    unsigned long address;
    std::string name;
};
bool SymbolBefore(const Symbol &a, const Symbol &b) { return a.address < b.address; }
std::vector<Symbol> symbols;
bool symbolsLoaded;
unsigned long symbolsBase, exeBias;
std::string exePath;

int FindExeBias(struct dl_phdr_info *info, size_t, void *bias)
{
    *(unsigned long *)bias = info->dlpi_addr;  // the main program comes first
    return 1;
}

pthread_mutex_t symbolsLock = PTHREAD_MUTEX_INITIALIZER;

void LoadSymbolsLocked();

// the symbols, read once (the watchdog's and PortDescribeAddress's threads may both ask)
void LoadSymbols()
{
    pthread_mutex_lock(&symbolsLock);
    LoadSymbolsLocked();
    pthread_mutex_unlock(&symbolsLock);
}

void LoadSymbolsLocked()
{
    if (symbolsLoaded)
        return;
    symbolsLoaded = true;
    char path[4096];
    ssize_t length = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (length <= 0)
        return;
    path[length] = '\0';
    exePath = path;
    dl_iterate_phdr(FindExeBias, &exeBias);
    FILE *file = fopen((exePath + ".symbols.txt").c_str(), "r");
    if (!file)
        return;
    char line[4096];
    while (fgets(line, sizeof(line), file)) {
        if (line[0] == '#') {
            const char *base = strstr(line, ", base ");
            if (base)
                symbolsBase = strtoul(base + 7, NULL, 16);
            continue;
        }
        char *end;
        unsigned long address = strtoul(line, &end, 16);
        if (end == line || *end != ' ')
            continue;
        std::string name(end + 1);
        while (!name.empty() && (name[name.size() - 1] == '\n' || name[name.size() - 1] == '\r'))
            name.erase(name.size() - 1);
        // the readable name after the tab, when the file has one
        size_t tab = name.find('\t');
        if (tab != std::string::npos)
            name = name.substr(tab + 1);
        Symbol symbol = {address, name};
        symbols.push_back(symbol);
    }
    fclose(file);
    std::sort(symbols.begin(), symbols.end(), SymbolBefore);
}

std::string Describe(void *frame)
{
    char text[256];
    unsigned long address = (unsigned long)frame;
    Dl_info info;
    bool found = dladdr(frame, &info) != 0;
    // the exe is a PIE linked at 0 (or at the symbols file's base): its load address is its bias
    bool inExe = found && (unsigned long)info.dli_fbase == exeBias + symbolsBase;
    if (inExe && !symbols.empty()) {
        // a return address: the call is the byte before it
        unsigned long at = address - exeBias + symbolsBase - 1;
        Symbol key = {at, std::string()};
        std::vector<Symbol>::const_iterator it = std::upper_bound(symbols.begin(), symbols.end(), key, SymbolBefore);
        if (it != symbols.begin()) {
            --it;
            snprintf(text, sizeof(text), "%#lx %s+%#lx", address, it->name.c_str(), at + 1 - it->address);
            return text;
        }
    }
    if (found && info.dli_sname)
        snprintf(text, sizeof(text), "%#lx %s+%#lx (%s)", address, info.dli_sname,
                 address - (unsigned long)info.dli_saddr, info.dli_fname ? info.dli_fname : "?");
    else if (found && info.dli_fname)
        snprintf(text, sizeof(text), "%#lx %s+%#lx", address, info.dli_fname, address - (unsigned long)info.dli_fbase);
    else
        snprintf(text, sizeof(text), "%#lx", address);
    return text;
}

// ---- /proc ----

std::string ReadSmallFile(const char *path)
{
    char text[512];
    int file = open(path, O_RDONLY);
    if (file < 0)
        return "";
    ssize_t length = read(file, text, sizeof(text) - 1);
    close(file);
    if (length <= 0)
        return "";
    text[length] = '\0';
    while (length > 0 && (text[length - 1] == '\n' || text[length - 1] == '\r'))
        text[--length] = '\0';
    return text;
}

std::vector<int> Threads()
{
    std::vector<int> tids;
    DIR *dir = opendir("/proc/self/task");
    if (!dir)
        return tids;
    while (struct dirent *entry = readdir(dir))
        if (entry->d_name[0] >= '0' && entry->d_name[0] <= '9')
            tids.push_back(atoi(entry->d_name));
    closedir(dir);
    std::sort(tids.begin(), tids.end());
    return tids;
}

std::string ThreadName(int tid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    return ReadSmallFile(path);
}

// the thread's state letter and its CPU time in clock ticks
void ThreadStat(int tid, char *state, unsigned long long *ticks)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    std::string stat = ReadSmallFile(path);
    *state = '?';
    *ticks = 0;
    size_t paren = stat.rfind(')');
    if (paren == std::string::npos)
        return;
    unsigned long utime = 0, stime = 0;
    char letter;
    // after the name: state, then fields 4-13, utime (14), stime (15)
    if (sscanf(stat.c_str() + paren + 1, " %c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &letter, &utime,
               &stime) == 3) {
        *state = letter;
        *ticks = (unsigned long long)utime + stime;
    }
}

bool LiveThread(int tid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%d", tid);
    return access(path, F_OK) == 0;
}

// the system call a thread is in, said plainly; a futex wait on a glibc mutex names the mutex's owner
std::string ThreadSyscall(int tid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%d/syscall", tid);
    std::string text = ReadSmallFile(path);
    if (text.empty() || text == "running")
        return text;
    long number = -1;
    unsigned long args[6] = {0};
    if (sscanf(text.c_str(), "%ld %lx %lx %lx %lx %lx %lx", &number, &args[0], &args[1], &args[2], &args[3],
               &args[4], &args[5]) < 1)
        return text;
    char out[256];
    bool futex = false;
#if defined(SYS_futex)
    futex = futex || number == SYS_futex;
#endif
#if defined(SYS_futex_time64)
    futex = futex || number == SYS_futex_time64;
#endif
    if (futex) {
        snprintf(out, sizeof(out), "futex(%#lx, op %lu)", args[0], args[1] & 0x7f);
        std::string said = out;
        // glibc's mutex: __lock first, __owner (a thread id) two ints on; read so that an address that's gone fails
        int words[3] = {0, 0, 0};
        struct iovec local = {words, sizeof(words)}, remote = {(void *)args[0], sizeof(words)};
        int owner = process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)sizeof(words) ? words[2] : 0;
        if (owner > 0 && LiveThread(owner)) {
            snprintf(out, sizeof(out), ": if a mutex, held by thread %d \"%s\"", owner, ThreadName(owner).c_str());
            said += out;
        }
        return said;
    }
    const char *name = NULL;
    switch (number) {
#if defined(SYS_poll)
    case SYS_poll: name = "poll"; break;
#endif
#if defined(SYS_ppoll)
    case SYS_ppoll: name = "ppoll"; break;
#endif
#if defined(SYS_ppoll_time64)
    case SYS_ppoll_time64: name = "ppoll"; break;
#endif
#if defined(SYS_read)
    case SYS_read: name = "read"; break;
#endif
#if defined(SYS_ioctl)
    case SYS_ioctl: name = "ioctl"; break;
#endif
#if defined(SYS_nanosleep)
    case SYS_nanosleep: name = "nanosleep"; break;
#endif
#if defined(SYS_clock_nanosleep)
    case SYS_clock_nanosleep: name = "clock_nanosleep"; break;
#endif
#if defined(SYS_clock_nanosleep_time64)
    case SYS_clock_nanosleep_time64: name = "clock_nanosleep"; break;
#endif
#if defined(SYS_epoll_wait)
    case SYS_epoll_wait: name = "epoll_wait"; break;
#endif
#if defined(SYS_pread64)
    case SYS_pread64: name = "pread"; break;
#endif
    default: break;
    }
    if (name)
        snprintf(out, sizeof(out), "%s(%#lx, %#lx, %#lx)", name, args[0], args[1], args[2]);
    else
        snprintf(out, sizeof(out), "system call %ld", number);
    return out;
}

WaitRecord *RecordOf(int tid)
{
    for (WaitRecord *record = __atomic_load_n(&records, __ATOMIC_ACQUIRE); record; record = record->next)
        if (record->tid == tid)
            return record;
    return NULL;
}

// ---- the report ----

// seconds since a time PortNanoseconds gave (0 for one after now: a wait or beat that began during the report)
double SecondsSince(unsigned long long then)
{
    unsigned long long now = PortNanoseconds();
    return now > then ? (now - then) / 1e9 : 0.0;
}

void Report(const char *why)
{
    LoadSymbols();
    char *text = NULL;
    size_t length = 0;
    FILE *out = open_memstream(&text, &length);
    if (!out)
        return;
    time_t wall = time(NULL);
    struct tm local;
    localtime_r(&wall, &local);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);
    fprintf(out, "hang watchdog: %s (%s)\n", why, stamp);
    if (describeGame) {
        char game[256];
        game[0] = '\0';
        describeGame(game, sizeof(game));
        fprintf(out, "hang watchdog: %s; the main thread's last progress %.1f s ago\n", game,
                SecondsSince(lastBeat));
    }
    fprintf(out, "hang watchdog: exe %s, symbols %s (%u)\n", exePath.c_str(),
            symbols.empty() ? "not found" : "from its symbols file", (unsigned)symbols.size());

    std::vector<int> tids = Threads();
    int self = CurrentTid();
    // CPU time over the report: a thread that spins shows it
    std::vector<unsigned long long> ticksBefore(tids.size());
    for (size_t i = 0; i < tids.size(); i++) {
        char state;
        ThreadStat(tids[i], &state, &ticksBefore[i]);
    }
    unsigned long long reportStart = PortNanoseconds();
    std::vector<std::string> bodies(tids.size());
    for (size_t i = 0; i < tids.size(); i++) {
        int tid = tids[i];
        std::string body;
        char line[512];
        WaitRecord *record = RecordOf(tid);
        const char *what = record ? record->what : NULL;
        if (what) {
            snprintf(line, sizeof(line), "  waiting on %s", what);
            body += line;
            if (record->object) {
                snprintf(line, sizeof(line), " (%p)", record->object);
                body += line;
            }
            snprintf(line, sizeof(line), " for %.1f s\n", SecondsSince(record->since));
            body += line;
        }
        std::string call = ThreadSyscall(tid);
        if (!call.empty()) {
            body += "  in " + call + "\n";
        }
        if (tid == self) {
            body += "  (the watchdog)\n";
            bodies[i] = body;
            continue;
        }
        __atomic_store_n(&capture.count, -1, __ATOMIC_RELEASE);
        __atomic_store_n(&capture.tid, tid, __ATOMIC_RELEASE);
        int count = -1;
        if (syscall(SYS_tgkill, getpid(), tid, captureSignal) == 0) {
            for (int wait = 0; wait < 100 && count < 0; wait++) {
                count = __atomic_load_n(&capture.count, __ATOMIC_ACQUIRE);
                if (count < 0)
                    usleep(2000);
            }
        }
        __atomic_store_n(&capture.tid, 0, __ATOMIC_RELEASE);
        if (count < 0) {
            body += "  no backtrace (the thread blocks signals, or didn't run in 200 ms)\n";
        } else {
            // the handler's own frames first: from the frame after the signal's
            int first = 0;
            for (int f = 0; f < count; f++)
                if (Describe(capture.frames[f]).find("CaptureHandler") != std::string::npos)
                    first = f + 1;
            // the signal trampoline (__restore_rt / __kernel_sigreturn) comes next
            if (first < count && first > 0)
                first++;
            for (int f = first; f < count; f++) {
                snprintf(line, sizeof(line), "  #%-2d %s\n", f - first, Describe(capture.frames[f]).c_str());
                body += line;
            }
        }
        bodies[i] = body;
    }
    double seconds = (PortNanoseconds() - reportStart) / 1e9;
    long ticksPerSecond = sysconf(_SC_CLK_TCK);
    for (size_t i = 0; i < tids.size(); i++) {
        char state;
        unsigned long long ticks;
        ThreadStat(tids[i], &state, &ticks);
        double cpu = ticksPerSecond > 0 && seconds > 0.05
                         ? 100.0 * (ticks - ticksBefore[i]) / ticksPerSecond / seconds
                         : -1.0;
        fprintf(out, "thread %d \"%s\"%s: state %c", tids[i], ThreadName(tids[i]).c_str(),
                tids[i] == mainTid ? " (main)" : "", state);
        if (cpu >= 0.0)
            fprintf(out, ", %.0f%% CPU over the report's %.2f s", cpu, seconds);
        fprintf(out, "\n%s", bodies[i].c_str());
    }
    fprintf(out, "hang watchdog: end of the report\n");
    fclose(out);

    if (write(2, text, length) < 0) {
    }
    char name[64];
    strftime(name, sizeof(name), "/hang-%Y%m%d-%H%M%S.txt", &local);
    std::string path = std::string(PortUserDirectory()) + name;
    FILE *file = fopen(path.c_str(), "w");
    if (file) {
        fwrite(text, 1, length, file);
        fclose(file);
        fprintf(stderr, "hang watchdog: the report is in %s\n", path.c_str());
    }
    free(text);
}

void *WatchdogMain(void *)
{
    const int MAX_AUTOMATIC = 3;  // reports a run makes on its own; SIGQUIT and SIGUSR1 always make one
    int automatic = 0;
    bool stalled = false;
    unsigned long long stallStart = 0;
    for (;;) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 1;
        while (sem_timedwait(&wake, &until) != 0 && errno == EINTR) {
        }
        if (__atomic_load_n(&watchdogStopping, __ATOMIC_ACQUIRE))
            break;
        if (demanded) {
            demanded = 0;
            Report("asked for (SIGQUIT or SIGUSR1)");
        }
        if (!hangNs || !__atomic_load_n(&lastBeat, __ATOMIC_ACQUIRE) || __atomic_load_n(&userWaits, __ATOMIC_ACQUIRE))
            continue;
        // the beat first: one after the clock is read would be ahead of it
        unsigned long long beat = __atomic_load_n(&lastBeat, __ATOMIC_ACQUIRE);
        unsigned long long now = PortNanoseconds();
        if (!stalled && now - beat >= hangNs) {
            stalled = true;
            stallStart = beat;
            if (automatic < MAX_AUTOMATIC) {
                automatic++;
                char why[128];
                snprintf(why, sizeof(why), "the main thread has made no progress for %.1f s", (now - beat) / 1e9);
                Report(why);
            }
        } else if (stalled && beat != stallStart) {
            stalled = false;
            fprintf(stderr, "hang watchdog: the main thread went on after %.1f s (a long stall, not a hang)\n",
                    (beat - stallStart) / 1e9);
        }
    }
    return NULL;
}

}  // namespace

void PortHangWatchdogStart(void (*describe)(char *text, unsigned size))
{
    if (started)
        return;
    started = true;
    __atomic_store_n(&watchdogStopping, false, __ATOMIC_RELEASE);
    demanded = 0;
    userWaits = 0;
    describeGame = describe;
    mainTid = CurrentTid();
    const char *setting = getenv("GTASA_PORT_HANG_SECONDS");
    double seconds = setting ? atof(setting) : 10.0;
    hangNs = seconds > 0.0 ? (unsigned long long)(seconds * 1e9) : 0;
    // backtrace() loads libgcc's unwinder on its first call: done here, not in a signal handler
    void *frame[2];
    backtrace(frame, 2);
    sem_init(&wake, 0, 0);
    captureSignal = SIGRTMIN + 4;
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = CaptureHandler;
    action.sa_flags = SA_RESTART;
    sigaction(captureSignal, &action, &oldCapture);
    action.sa_handler = DemandHandler;
    sigaction(SIGQUIT, &action, &oldQuit);
    sigaction(SIGUSR1, &action, &oldUsr1);
    PortHangBeat();
    // the watchdog's own thread takes neither signal: they're for the others, and wake it through the semaphore
    sigset_t blocked, previous;
    sigemptyset(&blocked);
    sigaddset(&blocked, captureSignal);
    sigaddset(&blocked, SIGQUIT);
    sigaddset(&blocked, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &blocked, &previous);
    watchdogJoinable = pthread_create(&watchdogThread, NULL, WatchdogMain, NULL) == 0;
    if (watchdogJoinable)
        pthread_setname_np(watchdogThread, "HangWatchdog");
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
}

void PortHangWatchdogStop()
{
    if (!started) return;
    __atomic_store_n(&watchdogStopping, true, __ATOMIC_RELEASE);
    sem_post(&wake);
    if (watchdogJoinable) pthread_join(watchdogThread, NULL);
    watchdogJoinable = false;
    sigaction(captureSignal, &oldCapture, NULL);
    sigaction(SIGQUIT, &oldQuit, NULL);
    sigaction(SIGUSR1, &oldUsr1, NULL);
    sem_destroy(&wake);
    started = false;
    fprintf(stderr, "hang watchdog: stopped at game exit\n");
}

void PortDescribeAddress(const void *address, char *text, unsigned size)
{
    LoadSymbols();
    snprintf(text, size, "%s", Describe((void *)address).c_str());
}

void PortHangBeat()
{
    __atomic_store_n(&lastBeat, PortNanoseconds(), __ATOMIC_RELEASE);
}

void PortHangWaitForUser(bool waiting)
{
    if (waiting) {
        __atomic_add_fetch(&userWaits, 1, __ATOMIC_ACQ_REL);
        return;
    }
    // the beat before the count goes down: the watchdog that sees no wait sees a beat from after it
    PortHangBeat();
    __atomic_sub_fetch(&userWaits, 1, __ATOMIC_ACQ_REL);
}

void PortWaitNote(const char *what, const void *object)
{
    WaitRecord *record = ownRecord;
    if (!record) {
        if (!what)
            return;
        record = ownRecord = new WaitRecord();
        record->tid = CurrentTid();
        WaitRecord *head = __atomic_load_n(&records, __ATOMIC_ACQUIRE);
        do
            record->next = head;
        while (!__atomic_compare_exchange_n(&records, &head, record, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    }
    if (what) {
        record->object = object;
        record->since = PortNanoseconds();
    }
    __atomic_store_n(&record->what, what, __ATOMIC_RELEASE);
}

#else  // macOS: no /proc to read the threads from; the watchdog isn't there yet

void PortHangWatchdogStart(void (*)(char *, unsigned)) {}
void PortHangWatchdogStop() {}
void PortHangBeat() {}
void PortHangWaitForUser(bool) {}
void PortDescribeAddress(const void *address, char *text, unsigned size) { snprintf(text, size, "%p", address); }
void PortWaitNote(const char *, const void *) {}

#endif
