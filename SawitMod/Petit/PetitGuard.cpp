// ============================================================================
//  PetitGuard.cpp — 安卓端过检测 / 反上报
//
//  为什么用文件 IPC 而不是直接函数调用：与 PC 端一致（面板/独立模块都能用），
//  而且反作弊就算把我们的 so 卸载了，配置文件语义也一眼能看懂。
//
//  关键实现注意：
//   1) 所有 hook 内部只调用「原始函数」（trampoline），绝不再走 libc，避免递归；
//   2) maps 过滤走「临时文件 + dup」：调用方拿到的还是普通 fd，关闭即回收，
//      不会像「返回管道」那样被非 seekable 的读取方式察觉；
//   3) 字符串匹配一律小写比较，安卓上路径大小写混用很常见。
// ============================================================================
#include "PetitGuard.h"

#include "PetitHook.h"
#include "PetitCommon.h"

#include <dirent.h>
#include <errno.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <stdarg.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

#define TAG "PetitGuard"

namespace petitguard {
namespace {

// 性能探针：各 hook 调用次数（5 秒打一次，判断「卡」是否来自 hook 热路径）
std::atomic<unsigned> g_hookCalls[8];
const char *const kHookNames[8] = {"open", "openat", "access", "stat",
                                   "lstat", "readdir", "getaddrinfo", "ptrace"};

// ------------------------------------------------------------------ 原始函数
using t_open = int (*)(const char *, int, ...);
using t_openat = int (*)(int, const char *, int, ...);
using t_access = int (*)(const char *, int);
using t_stat = int (*)(const char *, struct stat *);
using t_lstat = int (*)(const char *, struct stat *);
using t_getaddrinfo = int (*)(const char *, const char *, const struct addrinfo *,
                             struct addrinfo **);
using t_ptrace = long (*)(int, ...);
using t_readdir = struct dirent *(*)(DIR *);

t_open g_open = nullptr;
t_openat g_openat = nullptr;
t_access g_access = nullptr;
t_stat g_stat = nullptr;
t_lstat g_lstat = nullptr;
t_getaddrinfo g_getaddrinfo = nullptr;
t_ptrace g_ptrace = nullptr;
t_readdir g_readdir = nullptr;
t_readdir g_readdir64 = nullptr;

std::atomic<bool> g_installed{false};
std::atomic<bool> g_enabled{true};
std::atomic<int> g_hooks{0};
std::atomic<bool> g_hideMaps{true};
std::atomic<bool> g_blockReports{true};
std::atomic<bool> g_hideRoot{true};
std::atomic<bool> g_antiDebug{true};

std::atomic<unsigned> g_blocked{0};
std::atomic<unsigned> g_sock{0};
std::atomic<unsigned> g_file{0};
std::atomic<unsigned> g_maps{0};
std::atomic<unsigned> g_ptraceCnt{0};

std::mutex g_lastMtx;
char g_last[128] = "";
char g_msg[128] = "未安装";

// 我们自己库的名字（maps 过滤用）
char g_selfName[96] = "libSawitMod.so";

void set_last(const char *what, const char *detail) {
    // 拦截可能非常频繁（readdir/maps 每秒几十次），日志按 500ms 限流，
    // 否则写日志本身就变成卡顿源（PC 端 SLOW-SCRIPT 刷爆日志的教训）
    static std::atomic<long long> lastLogMs{0};
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long now = (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    long long prev = lastLogMs.load();
    bool shouldLog = (now - prev) >= 500;
    {
        std::lock_guard<std::mutex> lk(g_lastMtx);
        snprintf(g_last, sizeof(g_last), "%s", what ? what : "");
    }
    if (shouldLog && detail && lastLogMs.compare_exchange_strong(prev, now)) {
        petit::Log("[Guard] 拦截 %s: %.100s", what ? what : "", detail);
    }
}

void bump(std::atomic<unsigned> &counter, const char *what, const char *detail) {
    counter.fetch_add(1);
    g_blocked.fetch_add(1);
    set_last(what, detail);
}

// ------------------------------------------------------------------ 匹配表
bool contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    const size_t hn = strlen(hay), nn = strlen(needle);
    if (nn > hn) return false;
    for (size_t i = 0; i + nn <= hn; i++) {
        size_t k = 0;
        for (; k < nn; k++) {
            char a = hay[i + k], b = needle[k];
            if (a >= 'A' && a <= 'Z') a = (char) (a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char) (b - 'A' + 'a');
            if (a != b) break;
        }
        if (k == nn) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
//  快速多模式匹配（性能关键）
//
//  旧实现：每个 open/stat/access 都要拿 19 个 root 标记逐个 contains_ci，
//  单个路径 ≈ 19 × 路径长 × 标记长 ≈ 1.5 万次字符比较；游戏加载资源时每秒
//  上万次文件系统调用 → 每秒上亿次比较，这是真机「卡」的主因之一。
//
//  新实现：一次性把小写化路径扫一遍，只在「首字符命中桶」的位置做 memcmp。
//  典型路径（60 字符）≈ 60 次循环 + 几次 memcmp，快 2 个数量级。
// ---------------------------------------------------------------------------
struct MarkTable {
    char pats[24][48];     // 小写化后的模式
    int  lens[24];
    int  count;
    unsigned firstMask[256];   // 首字符 → 模式位图
};

void build_table(MarkTable &t, const char *const *marks) {
    memset(&t, 0, sizeof(t));
    int i = 0;
    for (; marks[i] && i < 24; i++) {
        const size_t n = strlen(marks[i]);
        if (n == 0 || n >= sizeof(t.pats[0])) continue;
        for (size_t k = 0; k < n; k++) {
            char c = marks[i][k];
            t.pats[t.count][k] = (c >= 'A' && c <= 'Z') ? (char) (c - 'A' + 'a') : c;
        }
        t.pats[t.count][n] = 0;
        t.lens[t.count] = (int) n;
        const unsigned char fc = (unsigned char) t.pats[t.count][0];
        if (t.count < 32) t.firstMask[fc] |= (1u << t.count);
        t.count++;
    }
}

// hay 已经是小写（见 lower_copy）；不做大小写转换，纯 memcmp
bool contains_any_lower(const MarkTable &t, const char *hay, int n) {
    for (int i = 0; i < n; i++) {
        unsigned mask = t.firstMask[(unsigned char) hay[i]];
        while (mask) {
            const int idx = __builtin_ctz(mask);
            mask &= mask - 1;
            const int ml = t.lens[idx];
            if (i + ml <= n && memcmp(hay + i, t.pats[idx], (size_t) ml) == 0) return true;
        }
    }
    return false;
}

// 把路径小写化到栈缓冲；超长路径直接按「不匹配」处理（正常路径不会超过 512）
int lower_copy(char *dst, int cap, const char *src) {
    int n = 0;
    for (; src[n] && n < cap - 1; n++) {
        char c = src[n];
        dst[n] = (c >= 'A' && c <= 'Z') ? (char) (c - 'A' + 'a') : c;
    }
    dst[n] = 0;
    return n;
}

// root / 注入框架 / 调试器痕迹
// 注意：不要用裸 "/su" —— 会把 "/storage/.../suxxx" 这类正常路径一起挡掉
const char *const kRootMarks[] = {
        "/system/bin/su", "/system/xbin/su", "/sbin/su", "/su/bin/su",
        "/system/app/superuser", "magisk", "zygisk", "riru", "supersu",
        "busybox", "frida", "xposed", "lsposed", "edxposed", "substrate",
        "libsawitmod", "libpetit", "sawitmod", nullptr
};

// 上报域名关键字（getaddrinfo 命中即判失败）
const char *const kReportHosts[] = {
        "apm-api", "apm-log-upload", "log-upload", "logupload", "h5log",
        "dataupload", "telemetry", "astrolabe", "buried", "logplugin",
        nullptr
};

// 我们工作目录的固定前缀（只用于 readdir 过滤与 maps 过滤，
// **不能**用来挡 open/stat：Lua 脚本自己要读写这些文件）
const char *const kWorkDirMarks[] = {
        "/sdcard/petit/", "/storage/emulated/0/petit/", "/data/local/tmp/petit/",
        "/files/petit/", "/documents/petit/", "/library/application support/petit/",
        "/tmp/petit/", nullptr
};

// 表只建一次（线程安全的静态初始化）
const MarkTable &root_table() {
    static MarkTable t;
    static std::once_flag once;
    std::call_once(once, [] { build_table(t, kRootMarks); });
    return t;
}

const MarkTable &report_table() {
    static MarkTable t;
    static std::once_flag once;
    std::call_once(once, [] { build_table(t, kReportHosts); });
    return t;
}

bool path_is_blocked(const char *path) {
    if (!path || !g_hideRoot) return false;
    char low[512];
    const int n = lower_copy(low, sizeof(low), path);
    if (n <= 0) return false;
    return contains_any_lower(root_table(), low, n);
}

// 目录名里出现的「我们的目录」 → readdir 时跳过，反作弊枚举 /sdcard 看不到
bool name_is_ours(const char *name) {
    if (!name) return false;
    if (strcasecmp(name, "petit") == 0) return true;
    if (strcasecmp(name, ".petit_probe") == 0) return true;
    char low[512];
    const int n = lower_copy(low, sizeof(low), name);
    if (n <= 0) return false;
    // 只有两个标记：直接 memcmp 级判断，比走表还快
    static const char kA[] = "sawitmod";
    static const char kB[] = "libpetit";
    if (n >= (int) sizeof(kA) - 1) {
        for (int i = 0; i + (int) sizeof(kA) - 1 <= n; i++)
            if (memcmp(low + i, kA, sizeof(kA) - 1) == 0) return true;
    }
    if (n >= (int) sizeof(kB) - 1) {
        for (int i = 0; i + (int) sizeof(kB) - 1 <= n; i++)
            if (memcmp(low + i, kB, sizeof(kB) - 1) == 0) return true;
    }
    return false;
}

bool path_is_maps(const char *path) {
    if (!path) return false;
    // 单遍扫描：同时判断是否含 "/proc/" 与 "maps"（比两次 contains_ci 快）
    bool hasProc = false, hasMaps = false;
    for (const char *p = path; *p; p++) {
        if (!hasProc && p[0] == '/' && (p[1] | 0x20) == 'p') {
            const char *q = p + 1;
            static const char kProc[] = "proc/";
            bool ok = true;
            for (int k = 0; k < 5 && ok; k++) {
                char c = q[k];
                if (!c) { ok = false; break; }
                if (((c | 0x20)) != kProc[k]) ok = false;
            }
            if (ok) hasProc = true;
        }
        if (!hasMaps && (p[0] | 0x20) == 'm') {
            static const char kMaps[] = "maps";
            bool ok = true;
            for (int k = 0; k < 4 && ok; k++) {
                char c = p[k];
                if (!c) { ok = false; break; }
                if (((c | 0x20)) != kMaps[k]) ok = false;
            }
            if (ok) hasMaps = true;
        }
        if (hasProc && hasMaps) return true;
    }
    return false;
}

bool host_is_blocked(const char *host) {
    if (!host) return false;
    char low[512];
    const int n = lower_copy(low, sizeof(low), host);
    if (n <= 0) return false;
    return contains_any_lower(report_table(), low, n);
}

// ============================================================================
//  maps 过滤：把含我们库/工作目录的行删掉，写进临时文件，返回它的 fd
// ============================================================================
int filtered_maps_fd(const char *path) {
    const int fd = g_open ? g_open(path, O_RDONLY) : -1;
    if (fd < 0) return fd;

    std::string data;
    {
        char buf[8192];
        ssize_t n;
        data.reserve(64 * 1024);
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
            data.append(buf, (size_t) n);
            if (data.size() > 4 * 1024 * 1024) break;   // 防御
        }
    }
    close(fd);

    std::string out;
    out.reserve(data.size());
    size_t pos = 0;
    while (pos < data.size()) {
        size_t nl = data.find('\n', pos);
        if (nl == std::string::npos) nl = data.size();
        const std::string line = data.substr(pos, nl - pos);
        const bool hide = contains_ci(line.c_str(), g_selfName) ||
                          contains_ci(line.c_str(), "sawitmod") ||
                          contains_ci(line.c_str(), "libpetit") ||
                          contains_ci(line.c_str(), "/sdcard/petit/") ||
                          contains_ci(line.c_str(), "/data/local/tmp/petit/") ||
                          contains_ci(line.c_str(), "/magisk") ||
                          contains_ci(line.c_str(), "zygisk") ||
                          contains_ci(line.c_str(), "riru");
        if (!hide) {
            out += line;
            out += '\n';
        }
        pos = nl + 1;
    }

    // 临时文件放在工作目录（我们有写权限），写完立刻 unlink，靠 fd 存活
    char tpl[512];
    snprintf(tpl, sizeof(tpl), "%s.maps_%d_%lu", petit::Dir(), (int) getpid(),
             (unsigned long) pthread_self());
    int tfd = g_open ? g_open(tpl, O_RDWR | O_CREAT | O_TRUNC, 0600) : -1;
    if (tfd < 0) {
        // 退路：内存里没有可写的文件系统时，直接把原 fd 还回去（不隐藏）
        return g_open ? g_open(path, O_RDONLY) : -1;
    }
    size_t off = 0;
    while (off < out.size()) {
        ssize_t w = write(tfd, out.data() + off, out.size() - off);
        if (w <= 0) break;
        off += (size_t) w;
    }
    lseek(tfd, 0, SEEK_SET);
    unlink(tpl);
    bump(g_maps, "maps", path);
    return tfd;
}

// ============================================================================
//  hook 实现
// ============================================================================
int hook_open(const char *path, int flags, ...) {
    g_hookCalls[0].fetch_add(1, std::memory_order_relaxed);
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t) va_arg(ap, int);
        va_end(ap);
    }
    if (g_enabled) {
        if (path && path_is_maps(path) && g_hideMaps) {
            const int fd = filtered_maps_fd(path);
            if (fd >= 0) return fd;
        }
        if (path_is_blocked(path)) {
            bump(g_file, "path", path);
            errno = ENOENT;
            return -1;
        }
    }
    return g_open ? g_open(path, flags, mode) : -1;
}

int hook_openat(int dirfd, const char *path, int flags, ...) {
    g_hookCalls[1].fetch_add(1, std::memory_order_relaxed);
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t) va_arg(ap, int);
        va_end(ap);
    }
    if (g_enabled) {
        if (path && path_is_maps(path) && g_hideMaps) {
            const int fd = filtered_maps_fd(path);
            if (fd >= 0) return fd;
        }
        if (path_is_blocked(path)) {
            bump(g_file, "path", path);
            errno = ENOENT;
            return -1;
        }
    }
    return g_openat ? g_openat(dirfd, path, flags, mode) : -1;
}

int hook_access(const char *path, int mode) {
    g_hookCalls[2].fetch_add(1, std::memory_order_relaxed);
    if (g_enabled && path_is_blocked(path)) {
        bump(g_file, "access", path);
        errno = ENOENT;
        return -1;
    }
    return g_access ? g_access(path, mode) : -1;
}

int hook_stat(const char *path, struct stat *st) {
    g_hookCalls[3].fetch_add(1, std::memory_order_relaxed);
    if (g_enabled && path_is_blocked(path)) {
        bump(g_file, "stat", path);
        errno = ENOENT;
        return -1;
    }
    return g_stat ? g_stat(path, st) : -1;
}

int hook_lstat(const char *path, struct stat *st) {
    g_hookCalls[4].fetch_add(1, std::memory_order_relaxed);
    if (g_enabled && path_is_blocked(path)) {
        bump(g_file, "lstat", path);
        errno = ENOENT;
        return -1;
    }
    return g_lstat ? g_lstat(path, st) : -1;
}

int hook_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                     struct addrinfo **res) {
    if (g_enabled && g_blockReports && host_is_blocked(node)) {
        bump(g_sock, "host", node);
        return EAI_NONAME;
    }
    return g_getaddrinfo ? g_getaddrinfo(node, service, hints, res) : EAI_FAIL;
}

long hook_ptrace(int request, ...) {
    // PTRACE_ATTACH = 16, PTRACE_SEIZE = 0x4206：反调试只会用这两个
    if (g_enabled && g_antiDebug && (request == 16 || request == 0x4206)) {
        bump(g_ptraceCnt, "ptrace", "ATTACH/SEIZE");
        errno = EPERM;
        return -1;
    }
    // 其余请求透传（游戏自己的崩溃处理器要用 PEEKDATA 等）
    va_list ap;
    va_start(ap, request);
    void *a1 = va_arg(ap, void *);
    void *a2 = va_arg(ap, void *);
    void *a3 = va_arg(ap, void *);
    va_end(ap);
    return g_ptrace ? g_ptrace(request, a1, a2, a3) : -1;
}

// 目录枚举过滤：反作弊常 opendir("/sdcard") 看有没有奇怪目录，
// 这里把我们的目录名/文件名跳过（跳过之后继续取下一个，直到取到正常项或读空）
struct dirent *hook_readdir(DIR *dir) {
    g_hookCalls[5].fetch_add(1, std::memory_order_relaxed);
    if (!g_enabled || !g_readdir) return g_readdir ? g_readdir(dir) : nullptr;
    for (int guard = 0; guard < 4096; guard++) {
        struct dirent *e = g_readdir(dir);
        if (!e) return e;
        if (name_is_ours(e->d_name)) {
            bump(g_file, "readdir", e->d_name);
            continue;
        }
        return e;
    }
    return nullptr;
}

// ============================================================================
//  hook 安装
// ============================================================================
// 已挂过的地址表：安卓 64 位上有大量「同名同地址」的符号别名
// （readdir / readdir64、stat / stat64 …）。对同一个地址挂两次 Dobby，
// 第二次拿到的 trampoline 会指回第一次的 hook，形成
//   hook_readdir64 -> g_readdir64(=hook_readdir 的跳板) -> hook_readdir64 …
// 的无限递归，真机上表现为开机 1 秒后游戏栈溢出闪退（tombstone 里同一个 pc 刷 250 帧）。
// 性能探针：各 hook 的调用次数（每 5 秒打一次，判断「卡」是不是 hook 热路径造成的）
bool g_skipBti = true;   // BTI 模块是否跳过 hook（Android 16 防 SIGILL）
void *g_hooked[16];
int g_hookedCount = 0;

bool already_hooked(void *target) {
    for (int i = 0; i < g_hookedCount; i++) {
        if (g_hooked[i] == target) return true;
    }
    return false;
}

int hook_one(const char *sym, void *hook, void **orig, const char *label) {
    void *target = dlsym(RTLD_DEFAULT, sym);
    if (!target) {
        petit::Log("[Guard] 找不到 %s（跳过）", label);
        return 0;
    }
    if (already_hooked(target)) {
        petit::Log("[Guard] %s 与已挂载函数同地址（别名符号），跳过重复 hook", label);
        return 0;
    }
    // 说明：模块「声明 BTI」≠ 内核「强制 BTI」。
    // 真机上 Android 13 声明了但没强制（inline hook 正常），Android 16/HyperOS 会强制
    // （跳回函数中部 SIGILL）。所以这里不再按 BTI 跳过，照常挂；
    // 万一某机型真崩，崩溃自愈阶梯会在下次启动自动把 guard 关掉（crashCount>=1）。
    if (g_skipBti && petit::ModuleHasBti(target)) {
        petit::Log("[Guard] %s 所在模块声明了 BTI（照常尝试 hook；若闪退会自动降级）", label);
    }
    const int rc = petithook::Hook(target, hook, orig);
    petit::Log("[Guard] hook %s rc=%d", label, rc);
    if (rc == 0) {
        if (g_hookedCount < 16) g_hooked[g_hookedCount++] = target;
        return 1;
    }
    return 0;
}

void detect_self_name() {
    Dl_info info{};
    if (dladdr((void *) &detect_self_name, &info) && info.dli_fname) {
        const char *slash = strrchr(info.dli_fname, '/');
        snprintf(g_selfName, sizeof(g_selfName), "%s", slash ? slash + 1 : info.dli_fname);
        petit::Log("[Guard] 自身模块名 = %s", g_selfName);
    }
}

void load_cmd() {
    char buf[256];
    if (petit::ReadKV("PetitGuardCmd.txt", "enabled", buf, sizeof(buf))) g_enabled = atoi(buf) != 0;
    if (petit::ReadKV("PetitGuardCmd.txt", "hide_modules", buf, sizeof(buf)))
        g_hideMaps = atoi(buf) != 0;
    if (petit::ReadKV("PetitGuardCmd.txt", "report_block", buf, sizeof(buf)))
        g_blockReports = atoi(buf) != 0;
    if (petit::ReadKV("PetitGuardCmd.txt", "hide_root", buf, sizeof(buf)))
        g_hideRoot = atoi(buf) != 0;
    if (petit::ReadKV("PetitGuardCmd.txt", "anti_debug", buf, sizeof(buf)))
        g_antiDebug = atoi(buf) != 0;
}

void write_status() {
    FILE *f = petit::OpenWrite("PetitGuardStatus.txt");
    if (!f) return;
    {
        std::lock_guard<std::mutex> lk(g_lastMtx);
        fprintf(f, "installed=%d\n", g_installed ? 1 : 0);
        fprintf(f, "enabled=%d\n", g_enabled ? 1 : 0);
        fprintf(f, "hooks=%d\n", (int) g_hooks);
        fprintf(f, "hidden=%d\n", g_hideMaps ? 1 : 0);
        fprintf(f, "blocked=%u\n", (unsigned) g_blocked);
        fprintf(f, "sock_blocked=%u\n", (unsigned) g_sock);
        fprintf(f, "file_blocked=%u\n", (unsigned) g_file);
        fprintf(f, "maps_filtered=%u\n", (unsigned) g_maps);
        fprintf(f, "astrolabe_hooked=%d\n", (int) g_ptraceCnt);
        fprintf(f, "last=%s\n", g_last);
        fprintf(f, "msg=%s\n", g_msg);
    }
    fclose(f);
    petit::CommitWrite("PetitGuardStatus.txt");
}

void write_default_cmd() {
    if (petit::FileExists("PetitGuardCmd.txt")) return;
    FILE *f = petit::OpenWrite("PetitGuardCmd.txt");
    if (!f) return;
    fputs("# PetitGuard 安卓版配置（面板「杂项」页会覆盖写这里）\n"
          "enabled=1\n"
          "hide_modules=1\n"
          "report_block=1\n"
          "hide_root=1\n"
          "anti_debug=1\n", f);
    fclose(f);
    petit::CommitWrite("PetitGuardCmd.txt");
}

void *worker(void *) {
    petit_name_thread("petit-guard");
    petit::InitDir();
    detect_self_name();
    write_default_cmd();
    load_cmd();

    int hooks = 0;
    hooks += hook_one("open", (void *) &hook_open, (void **) &g_open, "open");
    hooks += hook_one("openat", (void *) &hook_openat, (void **) &g_openat, "openat");
    hooks += hook_one("access", (void *) &hook_access, (void **) &g_access, "access");
    hooks += hook_one("stat", (void *) &hook_stat, (void **) &g_stat, "stat");
    hooks += hook_one("lstat", (void *) &hook_lstat, (void **) &g_lstat, "lstat");
    hooks += hook_one("getaddrinfo", (void *) &hook_getaddrinfo, (void **) &g_getaddrinfo,
                      "getaddrinfo");
    hooks += hook_one("ptrace", (void *) &hook_ptrace, (void **) &g_ptrace, "ptrace");
    hooks += hook_one("readdir", (void *) &hook_readdir, (void **) &g_readdir, "readdir");

    g_hooks = hooks;
    g_installed = true;

    // 性能探针：每 5 秒报一次各 hook 的调用速率（判断「卡」是否来自这些热路径）
    pthread_t probe;
    if (pthread_create(&probe, nullptr, [](void *) -> void * {
            static unsigned last[8] = {0};
            for (;;) {
                struct timespec ts{5, 0};
                nanosleep(&ts, nullptr);
                unsigned cur[8];
                for (int k = 0; k < 8; k++) cur[k] = g_hookCalls[k].load(std::memory_order_relaxed);
                petit::Log("[Guard] 热路径 5s: open=%u openat=%u access=%u stat=%u lstat=%u "
                           "readdir=%u getaddrinfo=%u ptrace=%u",
                           cur[0] - last[0], cur[1] - last[1], cur[2] - last[2],
                           cur[3] - last[3], cur[4] - last[4], cur[5] - last[5],
                           cur[6] - last[6], cur[7] - last[7]);
                for (int k = 0; k < 8; k++) last[k] = cur[k];
            }
            return nullptr;
        }, nullptr) == 0) pthread_detach(probe);
    snprintf(g_msg, sizeof(g_msg), "已安装 %d 个钩子", hooks);
    petit::Log("[Guard] 安装完成：%d 个钩子，工作目录 %s", hooks, petit::Dir());
    write_status();

    for (;;) {
        usleep(200 * 1000);
        load_cmd();
        write_status();
    }
    return nullptr;
}

} // namespace

void Install() {
    static std::once_flag once;
    std::call_once(once, [] {
        pthread_t th;
        if (pthread_create(&th, nullptr, worker, nullptr) == 0) pthread_detach(th);
    });
}

void Tick() { load_cmd(); write_status(); }

void SetEnabled(bool on) {
    g_enabled = on;
    FILE *f = petit::OpenWrite("PetitGuardCmd.txt");
    if (!f) return;
    fprintf(f, "enabled=%d\nhide_modules=%d\nreport_block=%d\nhide_root=%d\nanti_debug=%d\n",
            on ? 1 : 0, g_hideMaps ? 1 : 0, g_blockReports ? 1 : 0, g_hideRoot ? 1 : 0,
            g_antiDebug ? 1 : 0);
    fclose(f);
    petit::CommitWrite("PetitGuardCmd.txt");
    petit::Log("[Guard] 总开关 -> %d", on ? 1 : 0);
}

bool Enabled() { return g_enabled; }
const char *WorkDir() { return petit::Dir(); }

Status Snapshot() {
    Status s{};
    std::lock_guard<std::mutex> lk(g_lastMtx);
    s.installed = g_installed ? 1 : 0;
    s.enabled = g_enabled ? 1 : 0;
    s.hooks = (int) g_hooks;
    s.hidden = g_hideMaps ? 1 : 0;
    s.blocked = g_blocked;
    s.sockBlocked = g_sock;
    s.fileBlocked = g_file;
    s.mapsFiltered = g_maps;
    s.ptraceBlocked = g_ptraceCnt;
    snprintf(s.last, sizeof(s.last), "%s", g_last);
    snprintf(s.msg, sizeof(s.msg), "%s", g_msg);
    return s;
}

} // namespace petitguard
