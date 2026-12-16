// ============================================================================
//  LuaHost.cpp — 安卓端 XLua 注入通道（PC 端 PetitLua.dll 的等价物）
//
//  与 PC 端 PetitLua.cpp 的对应关系：
//    PC GetModuleHandleW("xlua.dll")  →  安卓：dlsym(RTLD_DEFAULT) / ELF .dynsym 扫描
//    PC MH_CreateHook(lua_gettop)     →  安卓：DobbyHook(lua_gettop)
//    PC luaL_loadstring + lua_pcallk  →  安卓：同左（路 A）
//    PC (无)                          →  安卓：il2cpp hook LuaEnv.Tick + DoString（路 B）
//    PC PetitLua.cfg / PetitLua.log   →  安卓：同文件名，落在工作目录（/sdcard/Petit 等）
//
//  线程约束（PC 端踩过的坑，安卓同样成立）：
//    脚本必须在 Lua 线程执行，否则会破坏 Lua 栈。所以调度只发生在 hook 命中点。
//
//  性能约束（PC 端也踩过）：
//    1) 每个脚本只编译一次，之后走 registry 引用 / __petit_registry 函数调用；
//    2) 到期判断用单调钟 + nextDueHint，hook 热点上先做一次比较就返回；
//    3) 慢脚本（>8ms）限流打日志，避免日志本身拖帧。
// ============================================================================
#include "LuaHost.h"
#include "PetitAuth.h"

#include "Il2cppMini.h"
#include "PetitHook.h"
#include "PetitCommon.h"
#include "PetitScripts.h"

#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <pthread.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace luahost {
namespace {

// ------------------------------------------------------------------ 常量
constexpr int kMaxScripts = 12;   // PC v6.11 内嵌 9 个脚本，留余量
constexpr int kSlowUs = 8000;              // 单次脚本 >8ms 记为慢脚本
constexpr int LUA_REGISTRYINDEX_V = -1001000;

// ------------------------------------------------------------------ Lua C API
using t_gettop = int (*)(void *);
using t_settop = void (*)(void *, int);
using t_loadstring = int (*)(void *, const char *);
using t_pcall = int (*)(void *, int, int, int);
using t_pcallk = int (*)(void *, int, int, int, void *, void *);
using t_tolstring = const char *(*)(void *, int, size_t *);
using t_lref = int (*)(void *, int);
using t_rawgeti = void (*)(void *, int, long long);
using t_traceback = void (*)(void *, void *, const char *, int);
using t_type = int (*)(void *, int);

t_gettop g_gettop = nullptr;
t_settop g_settop = nullptr;
t_loadstring g_loadstring = nullptr;
t_pcallk g_pcallk = nullptr;
t_tolstring g_tolstring = nullptr;
t_lref g_lref = nullptr;
t_rawgeti g_rawgeti = nullptr;
t_traceback g_traceback = nullptr;
t_type g_type = nullptr;
bool g_useLua51Pcall = false;

// ------------------------------------------------------------------ 脚本表
struct ScriptEntry {
    char name[64];
    int intervalMs;
    int baseIntervalMs = 100;   // 配置里的原始 tick（自适应降频的回落目标）
    long long dueAt;                 // 绝对到期（单调 ms；0=立刻）
    int cachedRef;                   // 路 A：registry 引用
    bool primed;                     // 路 B：已编译进 __petit_registry
    unsigned compileFails;
    long long compileRetryAt;
    unsigned runs;
    unsigned blocked;    // 因未授权被跳过的次数
    unsigned slow;
    unsigned long long lastUs;
    unsigned long long sumUs;        // 累计耗时（算平均值用）
    unsigned long long maxUs;
    unsigned long long lastSlowLogMs;
};

struct HostState {
    std::atomic<int> stage{0};               // 0 等 / 1 装 hook / 2 就绪 / 3 失败
    std::atomic<bool> ready{false};
    std::atomic<bool> running{false};
    std::atomic<bool> enabled{true};
    std::atomic<unsigned> runs{0};
    std::atomic<uint64_t> luaState{0};
    std::atomic<int> mode{0};                // 1=符号 2=il2cpp
    std::atomic<long long> nextDueHint{0};
    std::atomic<unsigned> dueMask{0};
    std::atomic<unsigned long long> batchLastUs{0};   // 本次 tick 所有脚本执行总耗时
    std::atomic<unsigned long long> batchPeakUs{0};   // 历史峰值
    int prewarmLeft = 0;                  // 预热：还有几个脚本没编译
    unsigned long long prewarmPeakUs = 0; // 单次预编译峰值（诊断用）
    bool initPass = true;                 // 首轮执行：每拍只跑一个「从没跑过」的脚本
    std::atomic<unsigned> luaThreadId{0};
    std::atomic<long long> lastCfgCheck{0};

    ScriptEntry scripts[kMaxScripts];
    std::mutex cfgMtx;
    std::mutex stageMtx;

    // 路 B
    void *luaEnvClass = nullptr;
    void *luaEnvObj = nullptr;
    void *mTick = nullptr;
    void *pTick = nullptr;
    void *mDoString = nullptr;
    int rawLOffset = -1;
};

HostState g_hs;
std::string g_stageText = "启动中";

void schedule_from_hook();

// ------------------------------------------------------------------ 工具
long long now_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long) ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

long long now_us() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long) ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
}

void set_stage(const std::string &s) {
    {
        std::lock_guard<std::mutex> lk(g_hs.stageMtx);
        g_stageText = s;
    }
    petit::Log("[LuaHost] %s", s.c_str());
}

// ============================================================================
//  Mach-O 符号扫描
//  Android 扫描 .dynsym；iOS 上 XLua 通常静态链进 UnityFramework / 主程序：
//    1) 先 dlsym(RTLD_DEFAULT)
//    2) 再逐个已加载镜像 dlopen(RTLD_NOLOAD) 后 dlsym（导出符号）
//    3) 最后扫 LC_SYMTAB 的 nlist_64（未从导出表暴露但仍在符号表里的符号）
// ============================================================================
const char *const kWanted[] = {
        "lua_gettop", "lua_settop", "luaL_loadstring", "lua_pcallk",
        "lua_tolstring", "luaL_ref", "lua_rawgeti", "luaL_traceback", "lua_type",
};

uintptr_t scan_macho_for_symbol(const struct mach_header_64 *mh, intptr_t slide,
                                const char *want) {
    if (!mh || !want) return 0;
    const struct load_command *cmd =
            (const struct load_command *) ((const uint8_t *) mh + sizeof(*mh));
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        if (!cmd || cmd->cmdsize < sizeof(struct load_command)) break;
        if (cmd->cmd == LC_SYMTAB) {
            const struct symtab_command *st = (const struct symtab_command *) cmd;
            const struct nlist_64 *syms =
                    (const struct nlist_64 *) ((const uint8_t *) mh + st->symoff);
            const char *strs = (const char *) ((const uint8_t *) mh + st->stroff);
            for (uint32_t k = 0; k < st->nsyms; k++) {
                const struct nlist_64 &s = syms[k];
                if (s.n_value == 0) continue;
                if ((s.n_type & N_STAB) != 0) continue;
                if ((s.n_type & N_TYPE) != N_SECT) continue;
                if (s.n_un.n_strx == 0) continue;
                const char *nm = strs + s.n_un.n_strx;
                if (!nm || !nm[0]) continue;
                if (strcmp(nm, want) == 0 ||
                    (nm[0] == '_' && strcmp(nm + 1, want) == 0)) {
                    return (uintptr_t) (s.n_value + (uint64_t) slide);
                }
            }
        }
        cmd = (const struct load_command *) ((const uint8_t *) cmd + cmd->cmdsize);
    }
    return 0;
}

uintptr_t find_lua_symbol(const char *name) {
    if (!name) return 0;
    uintptr_t p = (uintptr_t) dlsym(RTLD_DEFAULT, name);
    if (p) return p;
    void *mainH = dlopen(nullptr, RTLD_LAZY);
    if (mainH) {
        p = (uintptr_t) dlsym(mainH, name);
        if (p) return p;
    }
    const uint32_t count = _dyld_image_count();
    for (uint32_t i = 0; i < count; i++) {
        const char *path = _dyld_get_image_name(i);
        if (!path || !path[0]) continue;
        void *h = dlopen(path, RTLD_LAZY | RTLD_NOLOAD);
        if (!h) continue;
        p = (uintptr_t) dlsym(h, name);
        if (p) return p;
        dlclose(h);
    }
    for (uint32_t i = 0; i < count; i++) {
        const struct mach_header_64 *mh =
                (const struct mach_header_64 *) _dyld_get_image_header(i);
        if (!mh || mh->magic != MH_MAGIC_64) continue;
        intptr_t slide = _dyld_get_image_vmaddr_slide(i);
        p = scan_macho_for_symbol(mh, slide, name);
        if (p) return p;
    }
    return 0;
}

bool bind_lua_pointers(const uintptr_t *p, const char *how) {
    g_gettop = (t_gettop) p[0];
    g_settop = (t_settop) p[1];
    g_loadstring = (t_loadstring) p[2];
    g_pcallk = (t_pcallk) p[3];
    g_tolstring = (t_tolstring) p[4];
    g_lref = (t_lref) p[5];
    g_rawgeti = (t_rawgeti) p[6];
    g_traceback = (t_traceback) p[7];
    g_type = (t_type) find_lua_symbol("lua_type");

    // lua_pcallk 是 5.2+；某些包是 LuaJIT/5.1，只有 lua_pcall
    if (!g_pcallk) {
        t_pcall pcall51 = (t_pcall) find_lua_symbol("lua_pcall");
        if (pcall51) {
            g_useLua51Pcall = true;
        }
    }
    const bool ok = g_gettop && g_settop && g_loadstring && (g_pcallk || g_useLua51Pcall);
    petit::Log("[LuaHost] %s: gettop=%p settop=%p loadstring=%p pcallk=%p tolstring=%p ref=%p rawgeti=%p",
               how, (void *) g_gettop, (void *) g_settop, (void *) g_loadstring,
               (void *) g_pcallk, (void *) g_tolstring, (void *) g_lref, (void *) g_rawgeti);
    return ok;
}

bool resolve_lua_symbols() {
    uintptr_t p[8] = {0};
    for (int i = 0; i < 8; i++) p[i] = find_lua_symbol(kWanted[i]);
    if (p[0] && p[2] && (p[3] || find_lua_symbol("lua_pcall"))) {
        return bind_lua_pointers(p, "iOS Mach-O");
    }
    petit::Log("[LuaHost] 未在任何模块里找到 lua_* 符号");
    return false;
}

int lua_pcall_any(void *L, int nargs, int nres) {
    if (g_pcallk) return g_pcallk(L, nargs, nres, 0, nullptr, nullptr);
    // Lua 5.1 / LuaJIT 包只有 lua_pcall：解析一次缓存住（这条是每 tick 的热路径）
    static t_pcall s_pcall51 = nullptr;
    static bool s_tried = false;
    if (!s_tried) {
        s_tried = true;
        s_pcall51 = (t_pcall) find_lua_symbol("lua_pcall");
    }
    if (s_pcall51) return s_pcall51(L, nargs, nres, 0);
    return -1;
}

// ============================================================================
//  脚本读取：优先工作目录同名 .lua（现场调试），否则用内嵌版（与 PC 同策略）
// ============================================================================
const EmbeddedScript *find_embedded(const char *fname) {
    if (!fname) return nullptr;
    const char *base = fname;
    for (const char *p = fname; *p; ++p) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    for (int i = 0; i < EMBEDDED_SCRIPT_COUNT; i++) {
        if (strcasecmp(g_embedded_scripts[i].name, base) == 0) return &g_embedded_scripts[i];
    }
    return nullptr;
}

char *read_script(const char *fname) {
    FILE *f = petit::Fopen(fname, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 0 && sz < 4 * 1024 * 1024) {
            char *buf = (char *) malloc((size_t) sz + 1);
            if (buf && fread(buf, 1, (size_t) sz, f) == (size_t) sz) {
                buf[sz] = 0;
                fclose(f);
                petit::Log("[LuaHost] %s: 使用工作目录里的脚本 (%ld B)", fname, sz);
                return buf;
            }
            free(buf);
        }
        fclose(f);
    }
    const EmbeddedScript *e = find_embedded(fname);
    if (!e) return nullptr;
    char *buf = (char *) malloc((size_t) e->len + 1);
    if (!buf) return nullptr;
    memcpy(buf, e->code, e->len);
    buf[e->len] = 0;
    return buf;
}

// ============================================================================
//  配置（PetitLua.cfg，与 PC 同格式：tick= / scripts=a.lua,b.lua@20）
// ============================================================================
void load_cfg_locked() {
    int tick = 100;
    int enabled = 1;
    std::vector<std::pair<std::string, int> > list;
    char buf[2048];

    if (petit::ReadKV("PetitLua.cfg", "tick", buf, sizeof(buf))) {
        int v = atoi(buf);
        if (v >= 0 && v <= 5000) tick = v;
    }
    if (petit::ReadKV("PetitLua.cfg", "enabled", buf, sizeof(buf))) {
        enabled = atoi(buf) ? 1 : 0;
    }
    if (petit::ReadKV("PetitLua.cfg", "scripts", buf, sizeof(buf)) && buf[0]) {
        char *save = nullptr;
        for (char *tok = strtok_r(buf, ",;", &save); tok; tok = strtok_r(nullptr, ",;", &save)) {
            while (*tok == ' ' || *tok == '\t') tok++;
            char *nl = strpbrk(tok, "\r\n");
            if (nl) *nl = 0;
            if (!*tok) continue;
            int iv = -1;
            char *at = strchr(tok, '@');
            if (at) {
                *at = 0;
                iv = atoi(at + 1);
                if (iv < 8) iv = 8;
                if (iv > 5000) iv = 5000;
            }
            if (*tok) list.emplace_back(std::string(tok), iv);
        }
    }

    if (list.empty()) {
        // 默认脚本表 = PC 端 PetitLua.cfg 的默认（去掉纯占位的 PetitLua.lua）
        // 共享扫描缓存脚本必须排第一（后面所有脚本都靠 petit_get_transforms）
    list.emplace_back("PetitLua.lua", 200);
    list.emplace_back("PetitCollect.lua", 120);
    list.emplace_back("PetitEat.lua", 100);
    list.emplace_back("PetitChatFull.lua", 500);
    list.emplace_back("PetitSkipTalk.lua", 200);   // 对话/过场跳过（PC v1.0）
    list.emplace_back("PetitChatWatch.lua", 1000); // 陌生人聊天旁路（低频轮询）
        list.emplace_back("PetitFish.lua", 100);
        list.emplace_back("PetitSeaHunt.lua", 100);
        list.emplace_back("PetitBugAuto.lua", 100);
        list.emplace_back("PetitChar.lua", 20);
    }

    int n = 0;
    for (auto &kv: list) {
        if (n >= kMaxScripts) break;
        ScriptEntry &e = g_hs.scripts[n];
        const int iv = kv.second > 0 ? kv.second : tick;
        // 只更新间隔，保留编译缓存/执行计数：
        // memset 会把 cachedRef / primed 一起清掉，等于每 2 秒把 5 个脚本重编译一遍
        // —— 真机实测会在 logcat 里刷 SLOW-SCRIPT（真机上抓到的第一个问题）。
        const bool sameName = (strcasecmp(e.name, kv.first.c_str()) == 0);
        if (!sameName) {
            memset(&e, 0, sizeof(e));
            snprintf(e.name, sizeof(e.name), "%s", kv.first.c_str());
            e.dueAt = 0;
        }
        e.intervalMs = (iv > 0) ? iv : 100;
        e.baseIntervalMs = e.intervalMs;
        n++;
    }
    g_hs.enabled = enabled != 0;
    g_hs.nextDueHint = 0;
}

int script_count() {
    // 读计数需要与配置写入互斥，但 hook 里不能拿锁 —— 用固定上限遍历名字非空即可
    int n = 0;
    for (int i = 0; i < kMaxScripts; i++) {
        if (g_hs.scripts[i].name[0]) n++;
    }
    return n;
}

// 配置文件改动才重载：面板写 cfg 是低频动作，这里用 mtime+size 判变化，
// 否则每 2 秒重载一次会把 dueAt 全部清零 → 5 个脚本每 2 秒各跑一次（真机踩过）。
bool cfg_changed() {
    struct stat st{};
    const char *p = petit::Path("PetitLua.cfg");
    if (stat(p, &st) != 0) return false;
    const long long sig = (long long) st.st_mtime * 1000000LL + (long long) st.st_size;
    static long long lastSig = -1;
    if (sig == lastSig) return false;
    lastSig = sig;
    return true;
}

void maybe_reload_cfg() {
    const long long t = now_ms();
    if (t - g_hs.lastCfgCheck.load() < 2000) return;
    g_hs.lastCfgCheck = t;
    if (!cfg_changed()) return;
    std::lock_guard<std::mutex> lk(g_hs.cfgMtx);
    load_cfg_locked();
    petit::Log("[LuaHost] 配置变更，已重载（scripts=%d, 编译缓存保留）", script_count());
}

// ============================================================================
//  状态文件（面板读）
// ============================================================================
void write_status() {
    FILE *f = petit::OpenWrite("PetitLuaStatus.txt");
    if (!f) return;
    fprintf(f, "ready=%d\n", g_hs.ready ? 1 : 0);
    fprintf(f, "mode=%s\n", ModeText());
    fprintf(f, "stage=%s\n", Stage());
    fprintf(f, "scripts=%d\n", script_count());
    fprintf(f, "runs=%u\n", (unsigned) g_hs.runs);
    fprintf(f, "enabled=%d\n", g_hs.enabled ? 1 : 0);
    fprintf(f, "state=%llu\n", (unsigned long long) g_hs.luaState.load());
    for (int i = 0; i < kMaxScripts; i++) {
        if (!g_hs.scripts[i].name[0]) continue;
        fprintf(f, "script_%d=%s@%d\n", i, g_hs.scripts[i].name, g_hs.scripts[i].intervalMs);
    }
    fclose(f);
    petit::CommitWrite("PetitLuaStatus.txt");
}

// ============================================================================
//  错误回溯
// ============================================================================
void log_lua_error(void *L, const char *fname) {
    size_t len = 0;
    const char *s = g_tolstring ? g_tolstring(L, -1, &len) : nullptr;
    petit::Log("[LuaHost] %s: 错误 %.*s", fname, (int) (len > 300 ? 300 : len),
               s ? s : "<非字符串>");
    if (!g_traceback || !g_gettop || !g_settop) return;
    const int top = g_gettop(L);
    g_traceback(L, L, nullptr, 1);
    const char *tb = g_tolstring(L, -1, &len);
    if (tb && len) {
        std::string copy(tb, len);
        size_t pos = 0;
        while (pos < copy.size()) {
            size_t nl = copy.find('\n', pos);
            if (nl == std::string::npos) nl = copy.size();
            if (nl > pos) petit::Log("[LuaHost]   tb| %s", copy.substr(pos, nl - pos).c_str());
            pos = nl + 1;
        }
    }
    g_settop(L, top);
}

// ============================================================================
//  路 A：符号直连（与 PC 完全一致）
// ============================================================================
// 脚本 -> 服务器功能位：没下发就不许跑（写死门槛，客户端无本地解锁入口）
const char *feature_of_script(const char *fname) {
    if (!fname) return nullptr;
    if (!strcmp(fname, "PetitLua.lua")) return nullptr;        // 共享缓存脚本：基础设施，不设门槛
    if (!strcmp(fname, "PetitEat.lua")) return "autoFarm";     // 自动进食 = 自动农务
    if (!strcmp(fname, "PetitChatFull.lua")) return "chat";    // 聊天完整显示
    if (!strcmp(fname, "PetitSkipTalk.lua")) return "autoFarm"; // 对话/过场跳过（剧本自动推进）
    if (!strcmp(fname, "PetitChatWatch.lua")) return "chat";    // 陌生人聊天
    if (!strcmp(fname, "PetitCollect.lua")) return "xb.collect";
    if (!strcmp(fname, "PetitFish.lua")) return "xb.fish";
    if (!strcmp(fname, "PetitSeaHunt.lua")) return "xb.seahunt";
    if (!strcmp(fname, "PetitBugAuto.lua")) return "xb.bugcatch";
    if (!strcmp(fname, "PetitChar.lua")) return "xb.char";
    return nullptr;
}

// ---------------------------------------------------------------------------
//  编译预热（只编译，不执行）
//
//  为什么要拆开：真机实测首次执行耗时 = 编译 + 运行，
//  PetitCollect 45KB 首跑 132ms、PetitChar 41ms、PetitFish 33ms —— 大头是
//  luaL_loadstring 编整份源码。如果等脚本「到期」才编译，那一下就是游戏里的硬卡顿。
//
//  这里在正常调度之前，先在 Lua 线程上一拍编一个（编译不进游戏逻辑，纯 CPU 小段），
//  全部就绪后再开始执行 → 游戏内不再出现「第一次跑某脚本猛顿一下」。
//  cachedRef 语义：>0 已编译引用；0 未编译；-1 不可用（脚本缺失/编译失败），不再重试。
// ---------------------------------------------------------------------------
// 脚本是否已授权（调度决策用；与 run_one_script_A 里的门槛保持一致）
bool script_licensed(const char *fname) {
    const char *feat = feature_of_script(fname);
    if (!feat) return true;                       // 基础设施脚本
    if (!petitauth::Gate(feat)) return false;
    if (!strcmp(feat, "xb.collect") && !petitauth::Gate("xb.shake")) return false;
    return true;
}

bool prewarm_one(void *L) {
    for (int i = 0; i < kMaxScripts; i++) {
        ScriptEntry &s = g_hs.scripts[i];
        if (!s.name[0] || s.cachedRef != 0) continue;
        // 没授权的脚本不预编译（省 CPU；等授权后第一次跑再编，属于罕见路径）
        bool allowed = script_licensed(s.name);
#ifdef PETIT_DEV_GATE
        allowed = true;   // 测量版：预编译也要放行，否则看不到全量预热数据
#endif
        if (!allowed) { s.cachedRef = -1; continue; }
        if (!g_loadstring || !g_lref) return false;
        char *code = read_script(s.name);
        if (!code) {
            s.cachedRef = -1;
            continue;
        }
        const int top = g_gettop ? g_gettop(L) : 0;
        const long long t0 = now_us();
        const int rc = g_loadstring(L, code);
        free(code);
        const long long dt = now_us() - t0;
        if (rc != 0) {
            g_settop(L, top);
            s.compileFails++;
            s.cachedRef = -1;
            petit::Log("[LuaHost] 预热编译 %s 失败 rc=%d", s.name, rc);
            continue;
        }
        s.cachedRef = g_lref(L, LUA_REGISTRYINDEX_V);
        g_settop(L, top);
        petit::Log("[LuaHost] 预热编译 %s 完成 %.1fms（尚未执行）", s.name, (double) dt / 1000.0);
        return true;
    }
    return false;
}

int run_one_script_A(void *L, const char *fname) {
    // 功能位门槛：未授权 / 功能位没下发 → 直接不执行（fail-closed）
    {
        static std::atomic<long long> lastLogMs{0};
        const char *feat = feature_of_script(fname);
        bool allowed = false;
        if (!feat) {
            allowed = true;      // 基础设施脚本（PetitLua.lua 共享扫描缓存）永远放行
        } else {
            allowed = petitauth::Gate(feat);
            if (allowed && !strcmp(feat, "xb.collect")) allowed = petitauth::Gate("xb.shake");
        }
#ifdef PETIT_DEV_GATE
        // 仅测量版（-DPETIT_DEV_GATE）：临时放开门槛验证脚本执行链路，
        // 这个宏**不会**出现在发布构建里（Android.mk 默认不带）。
        if (!allowed) {
            static bool once = false;
            if (!once) { once = true; petit::Log("[LuaHost][DEV] 门槛临时放行（测量版）"); }
            allowed = true;
        }
#endif
        if (!allowed) {
            const long long now = now_ms();
            long long prev = lastLogMs.load();
            if (now - prev > 10000 && lastLogMs.compare_exchange_strong(prev, now)) {
                petit::Log("[LuaHost] %s 未授权（需要功能位 %s），跳过执行", fname,
                           feat ? feat : "?");
            }
            return -1;
        }
    }
    ScriptEntry *se = nullptr;
    for (int i = 0; i < kMaxScripts; i++) {
        if (g_hs.scripts[i].name[0] && strcasecmp(g_hs.scripts[i].name, fname) == 0) {
            se = &g_hs.scripts[i];
            break;
        }
    }

    if (se && se->cachedRef > 0 && g_rawgeti) {
        const int top = g_gettop(L);
        g_rawgeti(L, LUA_REGISTRYINDEX_V, se->cachedRef);
        // 关键：换场景/换角色时游戏会重建 Lua 环境，registry 里的引用会失效
        // （真机现象：进图后所有脚本 pcall 失败 rc=2 "attempt to call a table value"，
        //  之后脚本再也不工作）。这里先验类型，不是函数就丢掉缓存重新编译。
        const int t = g_type ? g_type(L, -1) : 6;   // 6 = LUA_TFUNCTION
        if (t != 6) {
            g_settop(L, top);
            se->cachedRef = 0;
            se->compileFails = 0;
            static std::atomic<int> warnOnce{0};
            if (warnOnce.fetch_add(1) < 8)
                petit::Log("[LuaHost] %s: 缓存引用失效（type=%d），重新编译", fname, t);
        } else {
            const int rc = lua_pcall_any(L, 0, 0);
            if (rc != 0) {
                // 同样：调用失败就作废缓存，下个 tick 重新编译，避免永久卡死
                static std::atomic<int> failLog{0};
                const int n = failLog.fetch_add(1);
                if (n < 12 || (n % 200) == 0) {
                    petit::Log("[LuaHost] %s: pcall 失败 rc=%d（作废缓存后重编译）", fname, rc);
                    log_lua_error(L, fname);
                }
                g_settop(L, top);
                se->cachedRef = 0;
                se->compileFails = 0;
                return 0;
            }
            g_settop(L, top);
            return 1;
        }
    }

    if (se && se->compileFails > 0) {
        if (se->compileFails >= 5) return 0;
        if (now_ms() < se->compileRetryAt) return 0;
    }

    char *code = read_script(fname);
    if (!code) {
        petit::Log("[LuaHost] %s: 脚本不存在（工作目录与内嵌表都没有）", fname);
        return -1;
    }
    const int top = g_gettop(L);
    int rc = g_loadstring(L, code);
    free(code);
    if (rc != 0) {
        const unsigned n = se ? ++se->compileFails : 1;
        petit::Log("[LuaHost] %s: 编译失败 rc=%d (第 %u/5 次)", fname, rc, n);
        size_t len = 0;
        const char *s = g_tolstring ? g_tolstring(L, -1, &len) : nullptr;
        if (s) petit::Log("[LuaHost]   %.*s", (int) (len > 300 ? 300 : len), s);
        g_settop(L, top);
        if (se) {
            long long backoff = 1000LL << (n - 1);
            if (backoff > 16000) backoff = 16000;
            se->compileRetryAt = now_ms() + backoff;
            if (n >= 5) petit::Log("[LuaHost] %s: 放弃（连续 5 次编译失败，修好脚本后点重载）", fname);
        }
        return 0;
    }
    if (se) se->compileFails = 0;

    if (se && g_lref && g_rawgeti) {
        const int ref = g_lref(L, LUA_REGISTRYINDEX_V);
        if (ref > 0) {
            se->cachedRef = ref;
            g_rawgeti(L, LUA_REGISTRYINDEX_V, ref);
        }
    }
    rc = lua_pcall_any(L, 0, 0);
    if (rc != 0) {
        petit::Log("[LuaHost] %s: pcall 失败 rc=%d", fname, rc);
        log_lua_error(L, fname);
        g_settop(L, top);
        return 0;
    }
    g_settop(L, top);
    return 1;
}

int hook_gettop(void *L) {
    static thread_local bool inHook = false;
    // 性能：lua_gettop 每秒被调用几万~几十万次，不能每次都读时钟。
    // 与 PC 端同款做法：每 32 次采样一次，按 20 万次/秒算约 0.16ms 一次采样，
    // 对毫秒级调度无损；只有真的到期（或首次）才去执行脚本。
    static thread_local unsigned probeSkip = 0;
    if (!inHook && L) {
        inHook = true;
        if (!g_hs.luaState.load()) {
            g_hs.luaState = (uint64_t) (uintptr_t) L;
            g_hs.mode = 1;
            set_stage("已捕获 lua_State —— 路 A（符号直连）就绪");
            g_hs.ready = true;
        }
        // 注意：不能拿 L 变化来判断「换了主 state」——协程也是 lua_State，
        // 每帧都会变。缓存失效改为在 run_one_script_A 里做类型校验（lua_type）。
        const unsigned tid = (unsigned) (uintptr_t) pthread_self();
        if (g_hs.luaThreadId.load() == 0) g_hs.luaThreadId = tid;

        // 安全护栏：只在「Lua 栈很浅」时执行脚本。
        // lua_gettop 是热函数，游戏可能正处在 __index 元方法 / UI 回调里；
        // 在那种深栈状态下再压入我们的 chunk 执行，会撞见半初始化的对象
        // （真机进图时见过游戏 Lua 报 UIUtil.find_cmpt / LuaUtil.is_null 的错）。
        const int depth = g_gettop ? g_gettop(L) : 0;
        if (depth > 3) {
            inHook = false;
            return g_gettop ? g_gettop(L) : 0;
        }
        if ((++probeSkip & 31) == 0 || g_hs.dueMask.load()) {
            const unsigned mask = g_hs.dueMask.exchange(0);
            if (mask && g_hs.enabled && !g_hs.running.exchange(true)) {
                // 预热闸门：还有脚本没编译就先编一个（不执行），本拍不跑脚本
                if (g_hs.prewarmLeft > 0) {
                    const long long pw0 = now_us();
                    const bool did = prewarm_one(L);
                    const long long pwUs = now_us() - pw0;
                    if (pwUs > g_hs.prewarmPeakUs) g_hs.prewarmPeakUs = pwUs;
                    if (did) {
                        g_hs.prewarmLeft--;
                        {
                            char st[96];
                            snprintf(st, sizeof(st), "预热编译中（剩 %d 个脚本）", g_hs.prewarmLeft);
                            set_stage(st);
                        }
                        if (g_hs.prewarmLeft == 0) {
                            petit::Log("[LuaHost] 预热结束：全部脚本已编译（编译峰值 %.1fms，"
                                       "这部分开销已挪到游戏逻辑之外）",
                                       (double) g_hs.prewarmPeakUs / 1000.0);
                        }
                    } else {
                        // 没有可编译的了（缺授权/缺脚本），直接结束预热
                        g_hs.prewarmLeft = 0;
                        petit::Log("[LuaHost] 预热结束：无可编译脚本（峰值 %.1fms）",
                                   (double) g_hs.prewarmPeakUs / 1000.0);
                    }
                    g_hs.running = false;
                    schedule_from_hook();
                    inHook = false;
                    return g_gettop ? g_gettop(L) : 0;
                }
                const long long batchT0 = now_us();
                int deferred = 0;
                bool firstRunUsed = false;
                for (int i = 0; i < kMaxScripts; i++) {
                    if (!(mask & (1u << i))) continue;
                    if (!g_hs.scripts[i].name[0]) continue;
                    // 首轮执行闸门：脚本「第一次执行」往往要建表/反射/扫描
                    // （真机 PetitChar 首跑 161ms），如果几个脚本同一拍首跑会叠成硬卡顿。
                    // 首轮期间每拍只放行一个 runs==0 的脚本，其余顺延。
                    if (g_hs.initPass) {
                        // 只看「已授权且还没跑过」的脚本；未授权的脚本不参与首轮排队
                        if (g_hs.scripts[i].runs > 0 || !script_licensed(g_hs.scripts[i].name)) {
                            if (g_hs.scripts[i].runs == 0) g_hs.scripts[i].dueAt = 0;
                            continue;
                        }
                        if (firstRunUsed) {
                            g_hs.scripts[i].dueAt = 0;
                            continue;
                        }
                        firstRunUsed = true;
                        static char lastInitName[64] = {0};
                        if (strcmp(lastInitName, g_hs.scripts[i].name) != 0) {
                            snprintf(lastInitName, sizeof(lastInitName), "%s",
                                     g_hs.scripts[i].name);
                            char st[96];
                            snprintf(st, sizeof(st), "首轮执行：%s（每拍一个）",
                                     g_hs.scripts[i].name);
                            set_stage(st);
                        }
                    }
                    // 批处理预算：一个 tick 里脚本总耗时超过 5ms 就把剩下的顺延到下一拍，
                    // 避免「5 个脚本同时到期 → 一帧被吃掉 30ms」的卡顿（PC 端同思路）。
                    if (now_us() - batchT0 > 5000) {
                        deferred++;
                        g_hs.scripts[i].dueAt = 0;   // 下一拍立刻补
                        continue;
                    }
                const long long t0 = now_us();
                const int rcRun = run_one_script_A(L, g_hs.scripts[i].name);
                const long long dt = now_us() - t0;
                ScriptEntry &se = g_hs.scripts[i];
                if (rcRun < 0) {
                    // 未授权被门槛挡住：只记 gated，不污染耗时/成功次数统计
                    se.blocked++;
                    continue;
                }
                // ---- 单脚本自适应降频（in-world 实测必需）----
                // PetitFish 在场景里单次能吃 90~380ms（FindObjectsOfType + 反射），
                // 它会直接把 Unity 主线程的帧打崩。原则：谁慢压谁，不牵连其他脚本。
                {
                    const long long dtMs = dt / 1000;
                    // 单次 ≥60ms 的脚本（真机 fish 偶发 90~100ms）：
                    // 直接进 3 秒冷却 + tick 拉到 3 秒，避免同一个重脚本反复制造尖峰。
                    if (dtMs >= 60) {
                        se.intervalMs = 3000;
                        se.dueAt = now_ms() + 3000;
                        static std::atomic<int> coolN{0};
                        const int cn = coolN.fetch_add(1);
                        if (cn < 20 || (cn % 30) == 0) {
                            petit::Log("[LuaHost] %s 单次 %lldms 过重 -> 冷却 3 秒"
                                       "（tick=3000ms，之后按<6ms 逐步回落）",
                                       se.name, dtMs);
                        }
                    } else if (dtMs >= 25) {
                        int ni = (se.intervalMs > 0 ? se.intervalMs : se.baseIntervalMs) * 2;
                        if (ni > 1500) ni = 1500;
                        if (ni > se.intervalMs) {
                            se.intervalMs = ni;
                            static std::atomic<int> acDown{0};
                            const int n = acDown.fetch_add(1);
                            if (n < 24 || (n % 40) == 0) {
                                petit::Log("[LuaHost] %s 单次 %lldms 偏重 -> tick 降到 %dms"
                                           "（原始 %dms，跑快后自动回落）",
                                           se.name, dtMs, se.intervalMs, se.baseIntervalMs);
                            }
                        }
                    } else if (dtMs <= 6 && se.intervalMs > se.baseIntervalMs) {
                        int ni = se.intervalMs - se.intervalMs / 8 - 1;
                        if (ni < se.baseIntervalMs) ni = se.baseIntervalMs;
                        se.intervalMs = ni;
                    }
                }
                se.lastUs = (unsigned long long) dt;
                se.runs++;
                se.sumUs += (unsigned long long) dt;
                g_hs.runs++;
                if ((unsigned long long) dt > se.maxUs) se.maxUs = (unsigned long long) dt;
                if (dt > kSlowUs) {
                    se.slow++;
                    const long long tn = now_ms();
                    if (se.lastSlowLogMs == 0 || tn - (long long) se.lastSlowLogMs >= 2000) {
                        se.lastSlowLogMs = (unsigned long long) tn;
                        petit::Log("[LuaHost] SLOW-SCRIPT %s %.2fms (第 %u 次)", se.name,
                                   (double) dt / 1000.0, se.runs);
                    }
                }
                }
                if (g_hs.initPass) {
                    bool anyNew = false;
                    for (int k = 0; k < kMaxScripts; k++) {
                        if (!g_hs.scripts[k].name[0]) continue;
                        if (g_hs.scripts[k].runs != 0) continue;
                        if (script_licensed(g_hs.scripts[k].name)) anyNew = true;
                    }
                    if (!anyNew) {
                        g_hs.initPass = false;
                        set_stage(g_hs.mode == 1 ? "就绪（Lua 符号直连）" : "就绪");
                        petit::Log("[LuaHost] 首轮执行完成：所有已授权脚本都跑过一次");
                    }
                }
                {
                    const unsigned long long dtBatch = (unsigned long long) (now_us() - batchT0);
                    g_hs.batchLastUs = dtBatch;
                    if (dtBatch > g_hs.batchPeakUs.load()) g_hs.batchPeakUs = dtBatch;
                }
                g_hs.running = false;
            }
            schedule_from_hook();
        }
        inHook = false;
    }
    return g_gettop ? g_gettop(L) : 0;
}

// ============================================================================
//  路 B：il2cpp + LuaEnv.DoString
// ============================================================================
std::string long_bracket(int level, bool open) {
    std::string s = "[";
    for (int i = 0; i < level; i++) s += "=";
    s += open ? "[" : "]";
    return s;
}

int pick_bracket_level(const std::string &src) {
    for (int level = 0; level < 8; level++) {
        std::string close = long_bracket(level, false);
        if (src.find(close) == std::string::npos) return level;
    }
    return 8;
}

std::string make_load_chunk(const char *name, const char *src) {
    const std::string s(src);
    const int level = pick_bracket_level(s);
    std::string out;
    out.reserve(s.size() + 320);
    out += "do local f, e = (loadstring or load)(";
    out += long_bracket(level, true);
    out += s;
    out += long_bracket(level, false);
    out += ", '@";
    out += name;
    out += "'); if not f then error('compile: '..tostring(e)) end; "
           "__petit_registry = __petit_registry or {}; __petit_registry['";
    out += name;
    out += "'] = f end";
    return out;
}

bool dostring_on_luaenv(const std::string &chunk) {
    if (!g_hs.luaEnvObj || !g_hs.mDoString) return false;
    void *s = il2::NewString(chunk.c_str());
    if (!s) return false;
    void *params[1] = {s};
    void *exc = nullptr;
    il2::RuntimeInvoke(g_hs.mDoString, g_hs.luaEnvObj, params, &exc);
    if (exc) {
        petit::Log("[LuaHost] DoString 抛异常（chunk 头部 %.80s）", chunk.c_str());
        return false;
    }
    return true;
}

int run_one_script_B(const char *fname) {
    ScriptEntry *se = nullptr;
    for (int i = 0; i < kMaxScripts; i++) {
        if (g_hs.scripts[i].name[0] && strcasecmp(g_hs.scripts[i].name, fname) == 0) {
            se = &g_hs.scripts[i];
            break;
        }
    }
    if (!se) return -1;

    if (!se->primed) {
        if (se->compileFails >= 5) return 0;
        if (se->compileFails > 0 && now_ms() < se->compileRetryAt) return 0;
        char *code = read_script(fname);
        if (!code) return -1;
        const std::string chunk = make_load_chunk(se->name, code);
        free(code);
        if (!dostring_on_luaenv(chunk)) {
            const unsigned n = ++se->compileFails;
            long long backoff = 1000LL << (n - 1);
            if (backoff > 16000) backoff = 16000;
            se->compileRetryAt = now_ms() + backoff;
            petit::Log("[LuaHost] %s: 装载失败（第 %u/5 次）", fname, n);
            return 0;
        }
        se->primed = true;
        se->compileFails = 0;
        petit::Log("[LuaHost] %s: 已编译进 __petit_registry", fname);
    }

    char call[192];
    snprintf(call, sizeof(call),
             "local f = __petit_registry and __petit_registry['%s']; if f then f() end", se->name);
    return dostring_on_luaenv(std::string(call)) ? 1 : 0;
}

int hook_luaenv_tick(void *self, void *method) {
    static thread_local bool inHook = false;
    if (!inHook) {
        inHook = true;
        if (!g_hs.ready.load() && self) {
            g_hs.luaEnvObj = self;
            if (g_hs.rawLOffset >= 0) {
                const uintptr_t raw = *(uintptr_t *) ((char *) self + g_hs.rawLOffset);
                g_hs.luaState = (uint64_t) raw;
            }
            if (!g_hs.mDoString && g_hs.luaEnvClass) {
                g_hs.mDoString = il2::Method(g_hs.luaEnvClass, "DoString", 1);
            }
            g_hs.mode = 2;
            g_hs.ready = true;
            if (g_hs.mDoString) {
                set_stage("已接管 XLua.LuaEnv.Tick —— 路 B（DoString）就绪");
            } else {
                set_stage("拿到 LuaEnv 但 DoString(string) 未找到（路 B 不可用）");
            }
        }

        const unsigned mask = g_hs.dueMask.exchange(0);
        if (mask && g_hs.enabled && !g_hs.running.exchange(true)) {
            for (int i = 0; i < kMaxScripts; i++) {
                if (!(mask & (1u << i))) continue;
                if (!g_hs.scripts[i].name[0]) continue;
                const long long t0 = now_us();
                run_one_script_B(g_hs.scripts[i].name);
                const long long dt = now_us() - t0;
                ScriptEntry &se = g_hs.scripts[i];
                se.lastUs = (unsigned long long) dt;
                se.runs++;
                se.sumUs += (unsigned long long) dt;
                g_hs.runs++;
                if ((unsigned long long) dt > se.maxUs) se.maxUs = (unsigned long long) dt;
            }
            g_hs.running = false;
        }
        schedule_from_hook();
        inHook = false;
    }
    if (g_hs.pTick) {
        auto fn = (int (*)(void *, void *)) g_hs.pTick;
        return fn(self, method);
    }
    return 0;
}

// ============================================================================
//  调度（两条路共用）
// ============================================================================
void schedule_from_hook() {
    const long long now = now_ms();
    if (now < g_hs.nextDueHint.load()) return;
    unsigned add = 0;
    long long earliest = 0x7fffffffffffffffLL;
    const bool tickOn = g_hs.enabled.load();
    for (int i = 0; i < kMaxScripts; i++) {
        ScriptEntry &s = g_hs.scripts[i];
        if (!s.name[0]) continue;
        bool fire = false;
        if (s.dueAt == 0) fire = true;
        else if (tickOn && s.intervalMs > 0 && now >= s.dueAt) fire = true;
        if (fire) {
            s.dueAt = (tickOn && s.intervalMs > 0) ? (now + s.intervalMs) : (now + 3600000LL);
            add |= (1u << i);
        }
        if (s.dueAt < earliest) earliest = s.dueAt;
    }
    g_hs.nextDueHint = earliest;
    if (add) g_hs.dueMask |= add;
}

// ============================================================================
//  路 B 的解析：XLua.LuaEnv
// ============================================================================
bool resolve_il2cpp_luaenv() {
    if (!il2::Init()) {
        petit::Log("[LuaHost] il2cpp 不可用：%s", il2::LastError());
        return false;
    }
    std::string ns, img;
    void *cls = il2::ClassBySimpleName("LuaEnv", &ns, &img);
    if (!cls) {
        // 有的包命名空间是 XLua.LuaDLL 或干脆空
        cls = il2::ClassAnywhere("XLua", "LuaEnv");
        if (cls) ns = "XLua";
    }
    if (!cls) {
        petit::Log("[LuaHost] 找不到 LuaEnv 类（可能不是 XLua 游戏）");
        return false;
    }
    g_hs.luaEnvClass = cls;
    petit::Log("[LuaHost] LuaEnv = %s @ %s", il2::ClassName(cls).c_str(), img.c_str());

    static const char *kRaw[] = {"rawL", "L", "luaState", "luaStatePtr", "state", nullptr};
    for (int i = 0; kRaw[i]; i++) {
        const int off = il2::FieldOffset(il2::Field(cls, kRaw[i]));
        if (off >= 0) {
            g_hs.rawLOffset = off;
            petit::Log("[LuaHost] rawL 字段=%s offset=%d", kRaw[i], off);
            break;
        }
    }

    static const char *kTick[] = {"Tick", "Update", nullptr};
    for (int i = 0; kTick[i] && !g_hs.mTick; i++) {
        void *m = il2::Method(cls, kTick[i], 0);
        if (m) {
            g_hs.mTick = m;
            petit::Log("[LuaHost] %s() = %p", kTick[i], il2::MethodPtr(m));
        }
    }
    if (!g_hs.mTick) {
        petit::Log("[LuaHost] LuaEnv 上找不到无参 Tick()/Update()");
        return false;
    }
    if (!il2::MethodPtr(g_hs.mTick)) {
        petit::Log("[LuaHost] Tick 没有编译地址（被裁剪？）");
        return false;
    }
    g_hs.mDoString = il2::Method(cls, "DoString", 1);
    petit::Log("[LuaHost] DoString(string) = %p", g_hs.mDoString);
    return true;
}

// ============================================================================
//  安装线程
// ============================================================================
void *installer(void *) {
    petit_name_thread("petit-luahost");
    petit::InitDir();
    petit::Log("================================================================");
    petit::Log("[LuaHost] 安卓 XLua 注入通道启动 · 工作目录 %s", petit::Dir());
    set_stage("等待游戏 Lua 环境");

    {
        std::lock_guard<std::mutex> lk(g_hs.cfgMtx);
        load_cfg_locked();
        petit::Log("[LuaHost] 首次载入：scripts=%d", script_count());
        // 首次载入也要进预热：否则第一批脚本会在游戏里就地编译（130ms 级卡顿）
        g_hs.prewarmLeft = kMaxScripts;
        for (int i = 0; i < kMaxScripts; i++) {
            if (!g_hs.scripts[i].name[0]) continue;
            petit::Log("[LuaHost]   [%d] %s @ %dms", i, g_hs.scripts[i].name,
                       g_hs.scripts[i].intervalMs);
        }
    }
    write_status();

    // 安卓游戏冷启动到「XLua 初始化」可能要好几分钟（登录/公告/热更），
    // 所以这里**不设上限**：找不到就一直等，每 5 秒重试一次。
    // （PC 端等 xlua.dll 是 600×500ms；这里改成无限重试更贴合手机启动慢的现实）
    bool holed = false;
    int attempt = 0;
    int heartbeat = 0;
    for (;;) {
        if (!holed) {
            bool symOk = resolve_lua_symbols();
            bool il2Ok = false;
            if (!symOk) il2Ok = resolve_il2cpp_luaenv();

            if (symOk) {
                void *target = (void *) g_gettop;
                // Android 16 上如果 libxlua 也带 BTI，inline hook 会 SIGILL（真机已见）
                static bool btiChecked = false, btiHit = false;
                if (!btiChecked) {
                    btiChecked = true;
                    btiHit = petit::ModuleHasBti(target);
                    if (btiHit) petit::Log("[LuaHost] libxlua 带 BTI（Android 16），跳过 inline hook 防 SIGILL");
                }
                if (btiHit) { symOk = false; }
                if (!symOk) { } else {
                const int rc = petithook::Hook(target, (void *) &hook_gettop, (void **) &g_gettop);
                petit::Log("[LuaHost] Hook(lua_gettop)=%d", rc);
                if (rc == 0) {
                    g_hs.mode = 1;
                    holed = true;
                    set_stage("lua_gettop 已挂，等第一次 Lua 调用");
                } else {
                    set_stage("lua_gettop hook 失败，5 秒后重试");
                }
                }
            } else if (il2Ok) {
                const int rc = petithook::Hook(il2::MethodPtr(g_hs.mTick),
                                               (void *) &hook_luaenv_tick, (void **) &g_hs.pTick);
                petit::Log("[LuaHost] Hook(LuaEnv.Tick)=%d", rc);
                if (rc == 0) {
                    g_hs.mode = 2;
                    holed = true;
                    set_stage("LuaEnv.Tick 已挂，等第一帧");
                } else {
                    set_stage("LuaEnv.Tick hook 失败，5 秒后重试");
                }
            } else {
                if ((++attempt % 6) == 1) {
                    set_stage("等待 Lua 环境（lua_* 符号与 XLua.LuaEnv 都还没就绪）");
                }
            }
            write_status();
            if (!holed) {
                nano_ms_sleep(5000);
                continue;
            }
        }

        usleep(500 * 1000);
        maybe_reload_cfg();
        if ((++heartbeat % 6) == 0) {
            // 掉帧探针：这一批脚本一共吃了多少毫秒（这是「卡」的直接证据）
            {
                char buf[96];
                snprintf(buf, sizeof(buf), "batch last=%.2fms peak=%.2fms",
                         (double) g_hs.batchLastUs.load() / 1000.0,
                         (double) g_hs.batchPeakUs.load() / 1000.0);
                petit::Log("[LuaHost] %s", buf);
                // 自适应降频：整批脚本一次吃了 >12ms，说明这台机器扛不住当前频率。
                // 把所有脚本间隔 ×1.6（上限 500ms）并清空峰值，只在真的超了才动，
                // 避免用户在「开一堆功能」时被一帧 20~30ms 的卡顿打扰。
                if (g_hs.batchPeakUs.load() > 12000) {
                    int changed = 0;
                    for (int i = 0; i < kMaxScripts; i++) {
                        ScriptEntry &s = g_hs.scripts[i];
                        if (!s.name[0]) continue;
                        if (!strcmp(s.name, "PetitLua.lua")) continue;   // 共享缓存脚本必须快跑
                        int ni = s.intervalMs * 16 / 10;
                        if (ni < 60) ni = 60;
                        if (ni > 500) ni = 500;
                        if (ni != s.intervalMs) { s.intervalMs = ni; changed++; }
                    }
                    g_hs.batchPeakUs = 0;
                    if (changed) petit::Log("[LuaHost] 自适应降频：%d 个脚本间隔已上调（峰值 >12ms）", changed);
                }
                FILE *pf = petit::OpenWrite("PetitPerf.txt");
                if (pf) {
                    fprintf(pf, "%s\n", buf);
                    fprintf(pf, "warmup prewarmLeft=%d initPass=%d prewarmPeak=%.2fms\n",
                            g_hs.prewarmLeft, g_hs.initPass ? 1 : 0,
                            (double) g_hs.prewarmPeakUs / 1000.0);
                    fprintf(pf, "script,last_ms,peak_ms,avg_ms,runs,slow,gated\n");
                    for (int i = 0; i < kMaxScripts; i++) {
                        ScriptEntry &s = g_hs.scripts[i];
                        if (!s.name[0]) continue;
                        const double avg = s.runs ? (double) s.sumUs / 1000.0 / (double) s.runs : 0.0;
                        fprintf(pf, "%s,%.2f,%.2f,%.2f,%u,%u,%u\n", s.name,
                                (double) s.lastUs / 1000.0, (double) s.maxUs / 1000.0, avg,
                                s.runs, s.slow, s.blocked);
                    }
                    fclose(pf);
                    petit::CommitWrite("PetitPerf.txt");
                }
            }
            petit::SelfTest("hb");
            write_status();
            petit::Log("[LuaHost] 心跳 ready=%d mode=%s runs=%u stage=%s",
                       g_hs.ready ? 1 : 0, ModeText(), (unsigned) g_hs.runs, Stage());
        }
    }
    return nullptr;
}

} // namespace

// ---------------- 对外接口 ----------------
const char *ModeText() {
    switch (g_hs.mode.load()) {
        case 1: return "lua-symbol";
        case 2: return "il2cpp-dostring";
        default: return "-";
    }
}

void Install() {
    pthread_t th;
    if (pthread_create(&th, nullptr, installer, nullptr) == 0) pthread_detach(th);
}

bool Ready() { return g_hs.ready.load(); }
uint64_t State() { return g_hs.luaState.load(); }
int ScriptCount() { return script_count(); }
int RunCount() { return (int) g_hs.runs.load(); }

const char *Stage() {
    // 返回一串稳定的 C 字符串：用 thread_local 拷贝，避免与 set_stage 竞争
    static thread_local char buf[256];
    std::lock_guard<std::mutex> lk(g_hs.stageMtx);
    snprintf(buf, sizeof(buf), "%s", g_stageText.c_str());
    return buf;
}

void SetEnabled(bool on) {
    g_hs.enabled = on;
    for (int i = 0; i < kMaxScripts; i++) g_hs.scripts[i].dueAt = 0;
    g_hs.prewarmLeft = kMaxScripts;   // 重新预热（只编译不执行）
    g_hs.initPass = true;            // 首轮执行也重新摊开
    g_hs.nextDueHint = 0;
    petit::Log("[LuaHost] enabled=%d", on ? 1 : 0);
}

bool Enabled() { return g_hs.enabled.load(); }

void Reload() {
    for (int i = 0; i < kMaxScripts; i++) {
        g_hs.scripts[i].cachedRef = 0;
        g_hs.scripts[i].primed = false;
        g_hs.scripts[i].compileFails = 0;
        g_hs.scripts[i].compileRetryAt = 0;
        g_hs.scripts[i].dueAt = 0;
    }
    g_hs.nextDueHint = 0;
    petit::Log("[LuaHost] 重载：编译缓存已清空，下一帧全部重跑");
}

} // namespace luahost
