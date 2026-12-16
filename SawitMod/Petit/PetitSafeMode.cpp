// ============================================================================
//  PetitSafeMode.cpp — 崩溃自愈 / 安全模式实现（iOS）
// ============================================================================
#include "PetitSafeMode.h"

#include "PetitCommon.h"

#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <dlfcn.h>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>

namespace petitsafe {
namespace {

char g_workDir[256] = {0};
std::atomic<int> g_crash{0};

void resolve_pc_module(unsigned long pc, char *out, size_t cap) {
    out[0] = 0;
    Dl_info info{};
    if (dladdr((void *) pc, &info) && info.dli_fname) {
        const char *base = strrchr(info.dli_fname, '/');
        base = base ? base + 1 : info.dli_fname;
        unsigned long off = (unsigned long) ((uintptr_t) pc - (uintptr_t) info.dli_fbase);
        snprintf(out, cap, "%s+0x%lx", base, off);
        return;
    }
    snprintf(out, cap, "[pc]0x%lx", pc);
}

void crash_handler(int sig, siginfo_t *si, void *ctx) {
    const char *name = "?";
    unsigned long pc = 0;
    uint64_t *fp = nullptr;
    if (sig == SIGSEGV) name = "SIGSEGV";
    else if (sig == SIGABRT) name = "SIGABRT";
    else if (sig == SIGBUS) name = "SIGBUS";
    else if (sig == SIGILL) name = "SIGILL";
    else if (sig == SIGFPE) name = "SIGFPE";
#if defined(__arm64__) || defined(__aarch64__)
    if (ctx) {
        ucontext_t *uc = (ucontext_t *) ctx;
        pc = (unsigned long) __darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
        fp = (uint64_t *) (__darwin_arm_thread_state64_get_fp(uc->uc_mcontext->__ss) &
                           0x0000FFFFFFFFFFFFULL);
    }
#elif defined(__x86_64__)
    if (ctx) {
        ucontext_t *uc = (ucontext_t *) ctx;
        pc = (unsigned long) uc->uc_mcontext->__ss.__rip;
        fp = (uint64_t *) (uc->uc_mcontext->__ss.__rbp & 0x0000FFFFFFFFFFFFULL);
    }
#endif
    char mod[256] = {0};
    if (pc) resolve_pc_module(pc, mod, sizeof(mod));
    char buf[320];
    snprintf(buf, sizeof(buf), "signal=%s(%d) faultAddr=%p pc=0x%lx module=%s\n",
             name, sig, si ? si->si_addr : nullptr, pc, mod[0] ? mod : "?");

    char bt[768];
    bt[0] = 0;
    size_t used = 0;
    int bn = 0;
    for (int i = 0; i < 8 && fp; i++) {
        if ((uintptr_t) fp < 0x1000) break;
        uint64_t ret = fp[1];
        if (ret < 0x1000) break;
        char m[160] = {0};
        resolve_pc_module((unsigned long) ret, m, sizeof(m));
        if (!m[0]) break;
        int w = snprintf(bt + used, sizeof(bt) - used, "%s#%d %s ", i ? "," : "", bn++, m);
        if (w <= 0) break;
        used += (size_t) w;
        if (used >= sizeof(bt) - 8) break;
        uint64_t *nfp = (uint64_t *) (fp[0] & 0x0000FFFFFFFFFFFFULL);
        if (nfp <= fp) break;
        fp = nfp;
    }
    if (!bt[0]) snprintf(bt, sizeof(bt), "bt=(unavailable)");

    char line[1200];
    snprintf(line, sizeof(line), "%s%s\n", buf, bt);
    if (g_workDir[0]) {
        char path[320];
        snprintf(path, sizeof(path), "%s/PetitCrash.txt", g_workDir);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            (void) write(fd, line, strlen(line));
            close(fd);
        }
    }
    (void) write(STDERR_FILENO, "Petit CRASH ", 12);
    (void) write(STDERR_FILENO, line, strlen(line));

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    sigaction(sig, &sa, nullptr);
    raise(sig);
}

void install_crash_handler() {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
}

std::atomic<bool> g_guard{true};
std::atomic<bool> g_vulkan{true};
std::atomic<bool> g_lua{true};
std::atomic<bool> g_panel{true};
std::atomic<bool> g_began{false};
std::atomic<bool> g_lastCrashed{false};

bool read_bool(const char *key, bool def) {
    char buf[32];
    if (!petit::ReadKV("PetitSafe.cfg", key, buf, sizeof(buf))) return def;
    return atoi(buf) != 0;
}

void *clear_marker_later(void *) {
    for (int i = 0; i < 8; i++) sleep(1);
    FILE *f = petit::OpenWrite("PetitRun.marker");
    if (f) {
        fprintf(f, "count=0\n");
        fclose(f);
        petit::CommitWrite("PetitRun.marker");
    }
    if (g_crash.load() > 0) petit::Log("[Safe] 启动存活 8 秒，崩溃计数已清零");
    return nullptr;
}

} // namespace

int CrashCount() { return g_crash.load(); }
bool LastCrashed() { return g_lastCrashed.load(); }
bool Guard() { return g_guard.load(); }
bool Vulkan() { return g_vulkan.load(); }
bool Lua() { return g_lua.load(); }
bool Panel() { return g_panel.load(); }

void Begin(const char *workDir) {
    if (g_began.exchange(true)) return;
    if (workDir) snprintf(g_workDir, sizeof(g_workDir), "%s", workDir);
    install_crash_handler();

    g_lastCrashed = petit::FileExists("PetitCrash.txt");
    if (g_lastCrashed.load()) {
        unlink(petit::Path("PetitCrash.txt"));
        petit::Log("[Safe] 上次留下了崩溃现场（PetitCrash.txt）-> 本次自动降级 inline hook");
    }

    int crash = 0;
    char buf[32];
    if (petit::ReadKV("PetitRun.marker", "count", buf, sizeof(buf))) crash = atoi(buf);
    if (crash < 0 || crash > 9) crash = 0;
    g_crash = crash;

    {
        FILE *f = petit::OpenWrite("PetitRun.marker");
        if (f) {
            fprintf(f, "count=%d\n", crash + 1);
            fclose(f);
            petit::CommitWrite("PetitRun.marker");
        }
    }
    pthread_t th;
    if (pthread_create(&th, nullptr, clear_marker_later, nullptr) == 0) pthread_detach(th);

    bool guard = read_bool("guard", true);
    bool overlay = read_bool("vulkan", true);
    bool lua = read_bool("lua", true);
    bool panel = read_bool("panel", true);

    const char *ladder = "-";
    if (crash >= 1) { guard = false; ladder = "关 guard(过检测 hook)"; }
    if (crash >= 2) { ladder = "关 inline hook（面板保留，只做指针收养）"; }
    if (crash >= 3) { overlay = false; ladder = "再关面板"; }
    if (crash >= 4) { lua = false; ladder = "再关 lua(脚本通道)"; }
    if (crash >= 5) { panel = false; ladder = "只留加载+日志"; }

    g_guard = guard;
    g_vulkan = overlay;
    g_lua = lua;
    g_panel = panel;

    petit::Log("[Safe] dir=%s crashCount=%d -> guard=%d panel=%d lua=%d %s",
               workDir ? workDir : "?", crash, guard ? 1 : 0, overlay ? 1 : 0,
               lua ? 1 : 0, ladder);
}

} // namespace petitsafe
