// ============================================================================
//  PetitCommon.cpp — iOS 版工作目录解析 / 文件 IPC / 日志
// ============================================================================
#include "PetitCommon.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <cstdarg>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <mutex>
#include <atomic>

namespace petit {
namespace {

constexpr size_t kPathMax = 512;
constexpr size_t kLogMaxBytes = 2 * 1024 * 1024;

char g_dir[kPathMax] = {0};
std::once_flag g_dirOnce;

FILE *g_log = nullptr;
std::mutex g_logMtx;
unsigned long long g_logBytes = 0;
bool g_logCapped = false;

bool mkdirs(const char *path) {
    char tmp[kPathMax];
    snprintf(tmp, sizeof(tmp), "%s", path);
    const size_t n = strlen(tmp);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] == '/') {
            tmp[i] = 0;
            mkdir(tmp, 0775);
            tmp[i] = '/';
        }
    }
    mkdir(tmp, 0775);
    struct stat st{};
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool writable(const char *dir) {
    char probe[kPathMax];
    snprintf(probe, sizeof(probe), "%s.petit_probe", dir);
    FILE *f = fopen(probe, "wb");
    if (!f) return false;
    fputc('1', f);
    fclose(f);
    unlink(probe);
    return true;
}

void try_dir(const char *cand, char *out, size_t cap, bool *ok) {
    if (*ok || !cand || !cand[0]) return;
    char buf[kPathMax];
    snprintf(buf, sizeof(buf), "%s", cand);
    size_t n = strlen(buf);
    while (n > 1 && buf[n - 1] == '/') buf[--n] = 0;
    if (!mkdirs(buf)) return;
    char withSlash[kPathMax];
    snprintf(withSlash, sizeof(withSlash), "%s/", buf);
    if (!writable(withSlash)) return;
    snprintf(out, cap, "%s", withSlash);
    *ok = true;
}

const char *home_dir() {
    const char *h = getenv("HOME");
    if (h && h[0]) return h;
    return "/tmp";
}

// 候选目录按优先级逐个试；命中就写进 out 并置 ok
void pick_candidates(char *out, size_t cap, bool *ok) {
    // 1) 显式指定（调试/打包时用）
    const char *env = getenv("PETIT_WORKDIR");
    if (env && env[0] && env[0] == '/') try_dir(env, out, cap, ok);

    // 2) App 的 Documents/Petit：与安卓的 /sdcard 对应，用户/文件 App 可见
    if (!*ok) {
        char b[kPathMax];
        snprintf(b, sizeof(b), "%s/Documents/Petit", home_dir());
        try_dir(b, out, cap, ok);
    }
    // 3) Library/Application Support/Petit（一定私有可写）
    if (!*ok) {
        char b[kPathMax];
        snprintf(b, sizeof(b), "%s/Library/Application Support/Petit", home_dir());
        try_dir(b, out, cap, ok);
    }
    // 4) /tmp/Petit 最后兜底
    if (!*ok) try_dir("/tmp/Petit", out, cap, ok);
}

void resolve() {
    bool ok = false;
    char out[kPathMax] = {0};
    pick_candidates(out, sizeof(out), &ok);
    if (!ok) {
        snprintf(out, sizeof(out), "/tmp/Petit/");
        mkdirs("/tmp/Petit");
    }
    snprintf(g_dir, sizeof(g_dir), "%s", out);
    // 透给 Lua：脚本用 os.getenv('PETIT_WORKDIR') 取工作目录
    setenv("PETIT_WORKDIR", g_dir, 1);
    fprintf(stderr, "[Petit] workdir = %s\n", g_dir);
}

bool reresolve() {
    static std::mutex m;
    std::lock_guard<std::mutex> lk(m);
    bool ok = false;
    char out[kPathMax] = {0};
    pick_candidates(out, sizeof(out), &ok);
    if (!ok || strcmp(out, g_dir) == 0) return false;
    snprintf(g_dir, sizeof(g_dir), "%s", out);
    setenv("PETIT_WORKDIR", g_dir, 1);
    fprintf(stderr, "[Petit] 工作目录重新解析 -> %s\n", g_dir);
    return true;
}

void open_log_locked() {
    if (g_log) return;
    char p[kPathMax];
    snprintf(p, sizeof(p), "%sPetit.log", g_dir);
    g_log = fopen(p, "wb");
    if (!g_log) {
        static std::atomic<int> warn{0};
        if (warn.fetch_add(1) < 5)
            fprintf(stderr, "[Petit] Petit.log 打不开: %s errno=%d (%s)\n", p, errno, strerror(errno));
    }
    if (g_log) {
        g_logBytes = 0;
        g_logCapped = false;
    }
}

std::string fallback_internal_dir() {
    char b[kPathMax];
    snprintf(b, sizeof(b), "%s/Library/Application Support/Petit", home_dir());
    if (!mkdirs(b)) return "";
    snprintf(b, sizeof(b), "%s/Library/Application Support/Petit/", home_dir());
    return std::string(b);
}

} // namespace

const char *InitDir() {
    std::call_once(g_dirOnce, resolve);
    return g_dir;
}

const char *Dir() { return InitDir(); }

const char *Path(const char *name) {
    InitDir();
    static thread_local char buf[kPathMax];
    if (!name) name = "";
    if (name[0] == '/') {
        snprintf(buf, sizeof(buf), "%s", name);
    } else {
        snprintf(buf, sizeof(buf), "%s%s", g_dir, name);
    }
    return buf;
}

FILE *Fopen(const char *name, const char *mode) {
    const char *p = Path(name);
    FILE *f = fopen(p, mode);
    if (!f) {
        static std::atomic<int> warn{0};
        if (warn.fetch_add(1) < 16)
            fprintf(stderr, "[Petit] fopen 失败: %s (%s) errno=%d\n", p, mode, errno);
    }
    return f;
}

void SelfTest(const char *tag) {
    InitDir();
    char p[kPathMax];
    snprintf(p, sizeof(p), "%s.selftest", g_dir);
    FILE *f = fopen(p, "wb");
    if (f) {
        fputs("ok", f);
        fclose(f);
        unlink(p);
        static std::atomic<int> okOnce{0};
        if (okOnce.fetch_add(1) < 3)
            fprintf(stderr, "[Petit][SelfTest %s] 工作目录可写 dir=%s\n", tag ? tag : "", g_dir);
        return;
    }

    const int e = errno;
    fprintf(stderr, "[Petit][SelfTest %s] 工作目录不可写 dir=%s errno=%d (%s)\n",
            tag ? tag : "", g_dir, e, strerror(e));

    if (reresolve()) {
        char p2[kPathMax];
        snprintf(p2, sizeof(p2), "%s.selftest", g_dir);
        FILE *f2 = fopen(p2, "wb");
        if (f2) {
            fclose(f2);
            unlink(p2);
            {
                std::lock_guard<std::mutex> lk(g_logMtx);
                if (g_log) {
                    fclose(g_log);
                    g_log = nullptr;
                }
            }
            fprintf(stderr, "[Petit][SelfTest] 重新解析后可写 -> %s\n", g_dir);
            return;
        }
    }

    const std::string internal = fallback_internal_dir();
    if (!internal.empty() && writable(internal.c_str())) {
        snprintf(g_dir, sizeof(g_dir), "%s", internal.c_str());
        setenv("PETIT_WORKDIR", g_dir, 1);
        {
            std::lock_guard<std::mutex> lk(g_logMtx);
            if (g_log) {
                fclose(g_log);
                g_log = nullptr;
            }
        }
        fprintf(stderr, "[Petit][SelfTest] 已切换工作目录 -> %s\n", g_dir);
        return;
    }
    fprintf(stderr, "[Petit][SelfTest] 切换内部目录也失败 errno=%d (%s)\n", errno, strerror(errno));
}

FILE *OpenWrite(const char *name) {
    InitDir();
    static thread_local char buf[kPathMax];
    snprintf(buf, sizeof(buf), "%s.tmp", Path(name));
    FILE *f = fopen(buf, "wb");
    if (!f) {
        static std::atomic<int> warn{0};
        if (warn.fetch_add(1) < 8)
            fprintf(stderr, "[Petit] OpenWrite 失败: %s errno=%d (%s)\n", buf, errno, strerror(errno));
    }
    return f;
}

void CommitWrite(const char *name) {
    char tmp[kPathMax];
    snprintf(tmp, sizeof(tmp), "%s.tmp", Path(name));
    if (rename(tmp, Path(name)) != 0) {
        FILE *src = fopen(tmp, "rb");
        if (src) {
            FILE *dst = fopen(Path(name), "wb");
            if (dst) {
                char chunk[4096];
                size_t n;
                while ((n = fread(chunk, 1, sizeof(chunk), src)) > 0) fwrite(chunk, 1, n, dst);
                fclose(dst);
            }
            fclose(src);
            unlink(tmp);
        }
    }
}

FILE *LogFile() {
    InitDir();
    std::lock_guard<std::mutex> lk(g_logMtx);
    open_log_locked();
    return g_log;
}

void Log(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    fprintf(stderr, "[Petit] %s\n", line);

    InitDir();
    std::lock_guard<std::mutex> lk(g_logMtx);
    open_log_locked();
    if (!g_log) return;
    if (g_logBytes >= kLogMaxBytes) {
        if (!g_logCapped) {
            g_logCapped = true;
            fputs("[LOG CAP] 超过 2MB，后续日志只进 stderr\n", g_log);
            fflush(g_log);
        }
        return;
    }
    char ts[32];
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(ts, sizeof(ts), "%H:%M:%S", &tmv);
    int n = fprintf(g_log, "[%s] %s\n", ts, line);
    if (n > 0) g_logBytes += (unsigned long long) n;
    fflush(g_log);
}

bool ReadKV(const char *name, const char *key, char *out, size_t cap) {
    FILE *f = Fopen(name, "rb");
    if (!f) return false;
    char line[512];
    bool hit = false;
    const size_t klen = strlen(key);
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == 0) continue;
        if (strncmp(p, key, klen) != 0) continue;
        char *q = p + klen;
        while (*q == ' ' || *q == '\t') q++;
        if (*q != '=') continue;
        q++;
        while (*q == ' ' || *q == '\t') q++;
        char *nl = strpbrk(q, "\r\n");
        if (nl) *nl = 0;
        if (out && cap) {
            snprintf(out, cap, "%s", q);
        }
        hit = true;
        break;
    }
    fclose(f);
    return hit;
}

int ReadInt(const char *name, const char *key, int def) {
    char buf[64];
    if (!ReadKV(name, key, buf, sizeof(buf))) return def;
    return (int) strtol(buf, nullptr, 10);
}

float ReadFloat(const char *name, const char *key, float def) {
    char buf[64];
    if (!ReadKV(name, key, buf, sizeof(buf))) return def;
    return (float) strtod(buf, nullptr);
}

bool FileExists(const char *name) {
    struct stat st{};
    return stat(Path(name), &st) == 0;
}

std::string Trim(const std::string &s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

bool StartsWith(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

bool ModuleHasBti(const void *) { return false; }
bool BtiEnforced() { return false; }

} // namespace petit
