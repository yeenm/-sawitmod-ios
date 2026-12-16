// ============================================================================
//  TimeAccel.cpp — 星布谷地 (com.miHoYo.Planet) 安卓 全局时间加速（唯一功能）
//
//  原理（与 PC 端 petit/time/PetitTime.c 同构）
//  ------------------------------------------
//  PC : hook QueryPerformanceCounter，虚拟时间轴 virtual = anchor + (real-anchor)*speed
//  And: 星布谷地 libunity.so / libil2cpp.so 每秒读几万次 clock_gettime(CLOCK_MONOTONIC)，
//       把这几个符号在引擎模块自己的 GOT 槽里换成我们的函数，返回缩放后的时间。
//
//  ★ 关键：只改 GOT，不改任何代码段
//  -------------------------------------------------
//  inline hook libc 的 clock_gettime 会被米哈游反作弊（libphoenix_native）判为篡改，
//  游戏白屏卡死；只改引擎模块的 GOT 表则不影响代码段，实测安全。
//
//  作用域 scope=
//    engine（默认）：libunity + libil2cpp + libmain
//    managed       ：只 libil2cpp / libmonosgen
//    global        ：所有拦得到的引擎模块
//  wall_clock=1 时连 gettimeofday / CLOCK_REALTIME 一起加速（会让登录对时失败，默认 0）
// ============================================================================

#include "TimeAccel.h"
#include "PetitCommon.h"
#include "GotPatch.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <mach/mach_time.h>

#define TAG "TimeAccel"
#define LOGI(...) petit::Log("[TimeAccel] " __VA_ARGS__)
#define LOGW(...) petit::Log("[TimeAccel][W] " __VA_ARGS__)

namespace ta {
namespace {

typedef int    (*fn_cgt)(clockid_t, struct timespec *);
typedef int    (*fn_gtod)(struct timeval *, void *);
typedef time_t (*fn_time)(time_t *);
typedef uint64_t (*fn_machabs)(void);

fn_cgt   real_cgt  = nullptr;
fn_gtod  real_gtod = nullptr;
fn_time  real_time = nullptr;
fn_machabs real_machabs  = nullptr;
fn_machabs real_machcont = nullptr;

std::atomic<bool>     g_installed{false};
std::atomic<bool>     g_patched{false};
std::atomic<uint64_t> g_totalCalls{0};
std::atomic<uint64_t> g_engineCalls{0};
std::atomic<uint64_t> g_managedCalls{0};
std::atomic<int>      g_patchedModules{0};

enum ModKind { KIND_ENGINE = 1, KIND_MANAGED = 2 };
enum Scope   { SCOPE_MANAGED = 0, SCOPE_ENGINE = 1, SCOPE_GLOBAL = 2 };

// ---------------------------------------------------------------------------
//  虚拟时间轴
// ---------------------------------------------------------------------------
struct Timeline {
    double anchorReal;
    double offset;
    double speed;
};
std::atomic<Timeline *> g_tl{nullptr};
std::mutex              g_rebaseMtx;

struct Mode { bool active; Scope scope; bool wallClock; };
std::atomic<Mode>   g_mode{{false, SCOPE_ENGINE, false}};
std::atomic<float>  g_speed{3.0f};
std::atomic<bool>   g_enabled{true};
std::atomic<bool>   g_wallClock{false};
std::atomic<int>    g_scope{SCOPE_ENGINE};
std::atomic<double> g_ratio{1.0};

static inline long long real_mono_ns() {
    struct timespec ts;
    if (real_cgt && real_cgt(CLOCK_MONOTONIC, &ts) == 0) {
        return (long long) ts.tv_sec * 1000000000LL + (long long) ts.tv_nsec;
    }
    // 兜底：iOS 的 monotonic 时基是 mach_absolute_time（GOT 只改游戏镜像，
    // 我们自己的调用不经游戏 GOT，不会递归）
    static mach_timebase_info_data_t tb{0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    const uint64_t ticks = mach_absolute_time();
    return (long long) ((double) ticks * (double) tb.numer / (double) tb.denom);
}

static inline double mach_ns_ratio() {
    static mach_timebase_info_data_t tb{0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return tb.denom ? (double) tb.numer / (double) tb.denom : 1.0;
}

static inline long long to_virtual(long long realNs) {
    Timeline *t = g_tl.load(std::memory_order_acquire);
    if (!t) return realNs;
    if (t->speed == 1.0) return realNs + (long long) t->offset;
    const double v = (double) realNs + t->offset +
                     ((double) realNs - t->anchorReal) * (t->speed - 1.0);
    return (long long) v;
}

void apply_state_locked(bool enabled, double speed) {
    if (speed < 1.0)  speed = 1.0;
    if (speed > 50.0) speed = 50.0;

    const long long real = real_mono_ns();
    Timeline *old = g_tl.load(std::memory_order_acquire);
    double offsetNow = 0.0;
    if (old) offsetNow = old->offset + ((double) real - old->anchorReal) * (old->speed - 1.0);

    const double newSpeed = enabled ? speed : 1.0;
    g_tl.store(new Timeline{(double) real, offsetNow, newSpeed}, std::memory_order_release);

    Mode m;
    m.active    = enabled || offsetNow != 0.0;
    m.scope     = (Scope) g_scope.load(std::memory_order_relaxed);
    m.wallClock = g_wallClock.load(std::memory_order_relaxed) && enabled;
    g_mode.store(m, std::memory_order_release);
}

void apply_state(bool enabled, double speed) {
    std::lock_guard<std::mutex> lk(g_rebaseMtx);
    apply_state_locked(enabled, speed);
}

static inline bool scope_allows(Scope scope, int kind) {
    switch (scope) {
        case SCOPE_GLOBAL:  return true;
        case SCOPE_ENGINE:  return kind == KIND_ENGINE || kind == KIND_MANAGED;
        case SCOPE_MANAGED:
        default:            return kind == KIND_MANAGED;
    }
}

// ---------------------------------------------------------------------------
//  被 GOT 指向的拦截函数（KIND 编译期确定）
// ---------------------------------------------------------------------------
template <int KIND>
static inline int do_clock_gettime(clockid_t clk, struct timespec *tp) {
    int r = real_cgt(clk, tp);
    if (r != 0 || !tp) return r;
    const Mode m = g_mode.load(std::memory_order_relaxed);
    if (!m.active) return r;

    bool clockOk;
    switch (clk) {
        case CLOCK_MONOTONIC:
#ifdef CLOCK_BOOTTIME
        case CLOCK_BOOTTIME:
#endif
            clockOk = true; break;
        case CLOCK_REALTIME:
#ifdef CLOCK_REALTIME_COARSE
        case CLOCK_REALTIME_COARSE:
#endif
            clockOk = m.wallClock; break;
        default:
            return r;
    }
    if (!clockOk) return r;
    if (g_enabled.load(std::memory_order_relaxed) && !scope_allows(m.scope, KIND)) return r;

    const long long realNs = (long long) tp->tv_sec * 1000000000LL + (long long) tp->tv_nsec;
    const long long v = to_virtual(realNs);
    tp->tv_sec  = (time_t) (v / 1000000000LL);
    tp->tv_nsec = (long) (v % 1000000000LL);
    g_totalCalls.fetch_add(1, std::memory_order_relaxed);
    if (KIND == KIND_ENGINE) g_engineCalls.fetch_add(1, std::memory_order_relaxed);
    else                     g_managedCalls.fetch_add(1, std::memory_order_relaxed);
    return r;
}

template <int KIND>
static inline int do_gettimeofday(struct timeval *tv, void *tz) {
    int r = real_gtod(tv, tz);
    if (r != 0 || !tv) return r;
    const Mode m = g_mode.load(std::memory_order_relaxed);
    if (!m.active || !m.wallClock) return r;
    if (g_enabled.load(std::memory_order_relaxed) && !scope_allows(m.scope, KIND)) return r;

    const long long realNs = (long long) tv->tv_sec * 1000000000LL + (long long) tv->tv_usec * 1000LL;
    const long long v = to_virtual(realNs);
    tv->tv_sec  = (time_t) (v / 1000000000LL);
    tv->tv_usec = (suseconds_t) ((v % 1000000000LL) / 1000LL);
    g_totalCalls.fetch_add(1, std::memory_order_relaxed);
    if (KIND == KIND_ENGINE) g_engineCalls.fetch_add(1, std::memory_order_relaxed);
    else                     g_managedCalls.fetch_add(1, std::memory_order_relaxed);
    return r;
}

template <int KIND>
static inline time_t do_time(time_t *out) {
    time_t r = real_time(out);
    const Mode m = g_mode.load(std::memory_order_relaxed);
    if (!m.active || !m.wallClock) return r;
    if (g_enabled.load(std::memory_order_relaxed) && !scope_allows(m.scope, KIND)) return r;

    const long long v = to_virtual((long long) r * 1000000000LL) / 1000000000LL;
    g_totalCalls.fetch_add(1, std::memory_order_relaxed);
    if (KIND == KIND_ENGINE) g_engineCalls.fetch_add(1, std::memory_order_relaxed);
    else                     g_managedCalls.fetch_add(1, std::memory_order_relaxed);
    if (out) *out = (time_t) v;
    return (time_t) v;
}

template <int KIND> int    icpt_cgt(clockid_t clk, struct timespec *tp) { return do_clock_gettime<KIND>(clk, tp); }
template <int KIND> int    icpt_gtod(struct timeval *tv, void *tz)        { return do_gettimeofday<KIND>(tv, tz); }
template <int KIND> time_t icpt_time(time_t *t)                          { return do_time<KIND>(t); }

// mach_absolute_time / mach_continuous_time（Unity iOS 的单调时基）
template <int KIND>
static inline uint64_t do_mach_time(fn_machabs realFn, bool continuous) {
    const uint64_t r = realFn ? realFn()
                              : (continuous ? mach_continuous_time() : mach_absolute_time());
    const Mode m = g_mode.load(std::memory_order_relaxed);
    if (!m.active) return r;
    if (g_enabled.load(std::memory_order_relaxed) && !scope_allows(m.scope, KIND)) return r;
    const double ratio = mach_ns_ratio();
    const long long ns = (long long) ((double) r * ratio);
    const long long v = to_virtual(ns);
    const uint64_t out = (uint64_t) ((double) v / ratio);
    g_totalCalls.fetch_add(1, std::memory_order_relaxed);
    if (KIND == KIND_ENGINE) g_engineCalls.fetch_add(1, std::memory_order_relaxed);
    else                     g_managedCalls.fetch_add(1, std::memory_order_relaxed);
    return out;
}
template <int KIND> uint64_t icpt_machabs()  { return do_mach_time<KIND>(real_machabs, false); }
template <int KIND> uint64_t icpt_machcont() { return do_mach_time<KIND>(real_machcont, true); }

// ---------------------------------------------------------------------------
//  给引擎模块打 GOT 补丁
// ---------------------------------------------------------------------------
struct PatchTarget { const char *image; int kind; };
const PatchTarget kTargets[] = {
        // iOS 的 Unity 把引擎/托管运行时合并进 UnityFramework.framework；
        // 主程序（"main"）按 ENGINE 统计。
        {"UnityFramework", KIND_MANAGED},
        {"main",           KIND_ENGINE},
};

std::mutex g_patchMtx;
char       g_done[8][40];
int        g_doneCount = 0;

bool already_done(const char *name) {
    for (int i = 0; i < g_doneCount; i++) if (!strcmp(g_done[i], name)) return true;
    return false;
}

int patch_all_loaded() {
    std::lock_guard<std::mutex> lk(g_patchMtx);
    int patchedNow = 0;
    for (const auto &t : kTargets) {
        if (already_done(t.image)) continue;
        if (!gp::Loaded(t.image)) continue;

        void *o1, *o2, *o3, *o4, *o5;
        if (t.kind == KIND_MANAGED) {
            o1 = gp::Replace(t.image, "clock_gettime", (void *) &icpt_cgt<KIND_MANAGED>);
            o2 = gp::Replace(t.image, "gettimeofday",  (void *) &icpt_gtod<KIND_MANAGED>);
            o3 = gp::Replace(t.image, "time",          (void *) &icpt_time<KIND_MANAGED>);
            o4 = gp::Replace(t.image, "mach_absolute_time",
                             (void *) &icpt_machabs<KIND_MANAGED>);
            o5 = gp::Replace(t.image, "mach_continuous_time",
                             (void *) &icpt_machcont<KIND_MANAGED>);
        } else {
            o1 = gp::Replace(t.image, "clock_gettime", (void *) &icpt_cgt<KIND_ENGINE>);
            o2 = gp::Replace(t.image, "gettimeofday",  (void *) &icpt_gtod<KIND_ENGINE>);
            o3 = gp::Replace(t.image, "time",          (void *) &icpt_time<KIND_ENGINE>);
            o4 = gp::Replace(t.image, "mach_absolute_time",
                             (void *) &icpt_machabs<KIND_ENGINE>);
            o5 = gp::Replace(t.image, "mach_continuous_time",
                             (void *) &icpt_machcont<KIND_ENGINE>);
        }
        if (!o1 && !o2 && !o3 && !o4 && !o5) continue;

        if (o1 && !real_cgt)  real_cgt  = (fn_cgt) o1;
        if (o2 && !real_gtod) real_gtod = (fn_gtod) o2;
        if (o3 && !real_time) real_time = (fn_time) o3;
        if (o4 && !real_machabs)  real_machabs  = (fn_machabs) o4;
        if (o5 && !real_machcont) real_machcont = (fn_machabs) o5;
        if (!real_cgt)  real_cgt  = (fn_cgt) dlsym(RTLD_DEFAULT, "clock_gettime");
        if (!real_gtod) real_gtod = (fn_gtod) dlsym(RTLD_DEFAULT, "gettimeofday");
        if (!real_time) real_time = (fn_time) dlsym(RTLD_DEFAULT, "time");

        snprintf(g_done[g_doneCount % 8], sizeof(g_done[0]), "%s", t.image);
        g_doneCount++;
        g_patchedModules.fetch_add(1);
        g_patched.store(true);
        patchedNow++;
        LOGI("GOT 补丁: %s [%s] clock_gettime=%p gettimeofday=%p time=%p "
             "mach_absolute_time=%p mach_continuous_time=%p",
             t.image, t.kind == KIND_ENGINE ? "ENGINE" : "MANAGED", o1, o2, o3, o4, o5);
    }
    return patchedNow;
}

// ---------------------------------------------------------------------------
//  配置文件
// ---------------------------------------------------------------------------
char              g_cfgPath[512] = {0};
std::atomic<bool> g_cfgOk{false};
long long         g_cfgStamp = -1;

void resolve_cfg_path() {
    if (g_cfgPath[0]) return;
    // iOS：与安卓同名的 timeaccel.cfg，落在 petit 工作目录（Documents/Petit）
    std::string p(petit::Dir());
    p += "timeaccel.cfg";
    snprintf(g_cfgPath, sizeof(g_cfgPath), "%s", p.c_str());
}

void write_cfg(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) { LOGW("无法创建配置 %s (errno=%d)", path, errno); return; }
    fprintf(f, "# TimeAccel —— 星布谷地 安卓 时间加速\n");
    fprintf(f, "# enabled=1 开 / 0 关    speed=倍率 1.0~50.0\n");
    fprintf(f, "# scope=engine(默认) / managed / global    wall_clock=1 连墙钟一起加速(会导致登录异常)\n\n");
    fprintf(f, "enabled=%d\nspeed=%.1f\nscope=%s\nwall_clock=%d\n",
            g_enabled.load() ? 1 : 0, g_speed.load(),
            g_scope.load() == SCOPE_GLOBAL ? "global" :
            (g_scope.load() == SCOPE_ENGINE ? "engine" : "managed"),
            g_wallClock.load() ? 1 : 0);
    fclose(f);
    g_cfgOk.store(true, std::memory_order_relaxed);
}

void apply_cfg_from_text(const char *text) {
    bool   enabled = g_enabled.load();
    double speed   = g_speed.load();
    bool   wall    = g_wallClock.load();
    int    scope   = g_scope.load();

    const char *p = text;
    while (p && *p) {
        const char *eol = strchr(p, '\n');
        const size_t len = eol ? (size_t) (eol - p) : strlen(p);
        char line[256];
        size_t n = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
        memcpy(line, p, n);
        line[n] = 0;
        p = eol ? eol + 1 : nullptr;

        char *s = line;
        while (*s == ' ' || *s == '\t' || *s == '\r') s++;
        if (*s == '#' || *s == 0) continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = s, *val = eq + 1;
        while (*val == ' ' || *val == '\t') val++;
        for (char *q = key + strlen(key); q > key && (q[-1] == ' ' || q[-1] == '\t'); --q) q[-1] = 0;
        for (char *q = val + strlen(val); q > val && (q[-1] == '\r' || q[-1] == ' ' || q[-1] == '\t'); --q) q[-1] = 0;

        if (!strcmp(key, "enabled"))         enabled = atoi(val) != 0;
        else if (!strcmp(key, "speed"))      speed   = atof(val);
        else if (!strcmp(key, "wall_clock")) wall    = atoi(val) != 0;
        else if (!strcmp(key, "scope")) {
            if (!strncmp(val, "gen", 3) || !strncmp(val, "GEN", 3))      scope = SCOPE_GLOBAL;
            else if (!strncmp(val, "eng", 3) || !strncmp(val, "ENG", 3)) scope = SCOPE_ENGINE;
            else                                                        scope = SCOPE_MANAGED;
        }
    }
    g_wallClock.store(wall);
    g_scope.store(scope);
    g_speed.store((float) speed);
    g_enabled.store(enabled);
    apply_state(enabled, speed);
    LOGI("配置生效: enabled=%d speed=%.2f scope=%s wall_clock=%d", enabled ? 1 : 0, speed,
         scope == SCOPE_GLOBAL ? "global" : (scope == SCOPE_ENGINE ? "engine" : "managed"),
         wall ? 1 : 0);
}

void load_cfg_if_changed(bool force) {
    resolve_cfg_path();
    if (!g_cfgPath[0]) return;
    struct stat st;
    if (stat(g_cfgPath, &st) != 0) {
        if (force) {
            write_cfg(g_cfgPath);
            apply_state(g_enabled.load(), g_speed.load());
            if (stat(g_cfgPath, &st) == 0)
                g_cfgStamp = (long long) st.st_mtime * 1000000LL + (long long) st.st_size;
        }
        return;
    }
    const long long stamp = (long long) st.st_mtime * 1000000LL + (long long) st.st_size;
    if (!force && stamp == g_cfgStamp) return;
    g_cfgStamp = stamp;
    FILE *f = fopen(g_cfgPath, "r");
    if (!f) return;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    g_cfgOk.store(true, std::memory_order_relaxed);
    LOGI("读取配置 %s (%zu 字节)", g_cfgPath, n);
    apply_cfg_from_text(buf);
}

// ---------------------------------------------------------------------------
//  监控线程
// ---------------------------------------------------------------------------
std::atomic<bool> g_monitorRun{false};

void *monitor_thread(void *) {
    petit_name_thread("petit-time-mon");
    long long lastReal = real_mono_ns(), lastVirt = to_virtual(lastReal), lastLog = lastReal;
    uint64_t  lastTotal = 0;
    bool      lastEnabled = false;
    int       tick = 0, cfgRetry = 0;

    while (g_monitorRun.load(std::memory_order_relaxed)) {
        struct timespec ts{0, 200 * 1000 * 1000};
        nanosleep(&ts, nullptr);

        if (++tick % 5 == 0) {
            load_cfg_if_changed(false);
            patch_all_loaded();
            if (!g_cfgOk.load(std::memory_order_relaxed) && cfgRetry < 100) {
                cfgRetry++;
                g_cfgPath[0] = 0;
                load_cfg_if_changed(true);
            }
        }

        const long long nowReal = real_mono_ns();
        const long long nowVirt = to_virtual(nowReal);
        const long long dReal = nowReal - lastReal, dVirt = nowVirt - lastVirt;
        lastReal = nowReal;
        lastVirt = nowVirt;
        if (dReal > 0) g_ratio.store((double) dVirt / (double) dReal);

        const bool enabled = g_enabled.load();
        if (enabled != lastEnabled) {
            lastEnabled = enabled;
            LOGI("加速%s speed=%.2f", enabled ? "开启" : "关闭", g_speed.load());
        }
        if (nowReal - lastLog >= 10LL * 1000000000LL) {
            const uint64_t tot = g_totalCalls.load();
            LOGI("心跳: enabled=%d speed=%.2f 实测倍率=%.2fx 改写=%llu/s (引擎 %llu / 托管 %llu) 累计=%llu 补丁模块=%d",
                 enabled ? 1 : 0, g_speed.load(), g_ratio.load(),
                 (unsigned long long) ((tot - lastTotal) / 10),
                 (unsigned long long) g_engineCalls.load(),
                 (unsigned long long) g_managedCalls.load(),
                 (unsigned long long) tot, g_patchedModules.load());
            lastTotal = tot;
            lastLog = nowReal;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
//  初始化线程
// ---------------------------------------------------------------------------
void *boot_thread(void *) {
    petit_name_thread("petit-time-boot");
    struct timespec d{1, 200 * 1000 * 1000};
    nanosleep(&d, nullptr);

    real_cgt  = (fn_cgt) dlsym(RTLD_DEFAULT, "clock_gettime");
    real_gtod = (fn_gtod) dlsym(RTLD_DEFAULT, "gettimeofday");
    real_time = (fn_time) dlsym(RTLD_DEFAULT, "time");

    {
        std::lock_guard<std::mutex> lk(g_rebaseMtx);
        g_tl.store(new Timeline{(double) real_mono_ns(), 0.0, 1.0}, std::memory_order_release);
    }

    for (int i = 0; i < 180; i++) {
        if (patch_all_loaded() > 0 && g_patchedModules.load() >= 2) break;
        struct timespec s{0, 500 * 1000 * 1000};
        nanosleep(&s, nullptr);
    }
    if (g_patchedModules.load() == 0) LOGW("没有给任何引擎模块打上 GOT 补丁");

    g_cfgPath[0] = 0;
    load_cfg_if_changed(true);

    g_monitorRun.store(true);
    pthread_t th;
    if (pthread_create(&th, nullptr, monitor_thread, nullptr) == 0) pthread_detach(th);
    LOGI("初始化完成 pid=%d 配置=%s", (int) getpid(), g_cfgPath);
    return nullptr;
}

} // namespace

// ---------------------------------------------------------------------------
//  对外接口
// ---------------------------------------------------------------------------
bool Install() {
    bool expected = false;
    if (!g_installed.compare_exchange_strong(expected, true)) return true;
    pthread_t th;
    if (pthread_create(&th, nullptr, boot_thread, nullptr) == 0) pthread_detach(th);
    return true;
}

void SetEnabled(bool on)  { g_enabled.store(on);    apply_state(on, g_speed.load());    LOGI("SetEnabled(%d)", on ? 1 : 0); }
void SetSpeed(float s)    { g_speed.store(s);       apply_state(g_enabled.load(), s);   LOGI("SetSpeed(%.2f)", s); }
void SetWallClock(bool on){ g_wallClock.store(on);  apply_state(g_enabled.load(), g_speed.load()); }
void SetEngineOnly(bool e){ g_scope.store(e ? SCOPE_ENGINE : SCOPE_GLOBAL); apply_state(g_enabled.load(), g_speed.load()); }

Status GetStatus() {
    Status s;
    s.enabled        = g_enabled.load();
    s.speed          = g_speed.load();
    s.wallClock      = g_wallClock.load();
    s.engineOnly     = g_scope.load() != SCOPE_MANAGED;
    s.installed      = g_patched.load();
    s.totalCalls     = g_totalCalls.load();
    s.engineCalls    = g_engineCalls.load();
    s.managedCalls   = g_managedCalls.load();
    s.patchedModules = g_patchedModules.load();
    s.observedRatio  = g_ratio.load();
    return s;
}

void PersistConfig() {
    resolve_cfg_path();
    if (!g_cfgPath[0]) return;
    write_cfg(g_cfgPath);
    struct stat st;
    if (stat(g_cfgPath, &st) == 0)
        g_cfgStamp = (long long) st.st_mtime * 1000000LL + (long long) st.st_size;
}

const char *ConfigPath() { resolve_cfg_path(); return g_cfgPath; }
void ReloadConfig()      { load_cfg_if_changed(true); }

} // namespace ta
