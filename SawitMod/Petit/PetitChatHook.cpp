// ============================================================================
//  PetitChatHook.cpp — 安卓版聊天钩子（PC PetitChatHook.cpp 的安卓移植）
//
//  和 PC 的差异
//  ------------
//  PC 用 MinHook 钩 IL2CPP 的 set_text；安卓这边：
//    1) 方法地址用 Il2cppMini（ClassAnywhere/ClassBySimpleName + Method/MethodPtr）
//       解析，不写死偏移，换了游戏版本也能重新解析；
//    2) 用 Dobby 挂 inline hook（和 LuaHost/Guard 同一套）；
//    3) **默认关闭**（PetitChatHook.cfg enabled=0）：set_text 太热，
//       开了之后每帧都会进我们的 hook，必须在用户明确需要兜底时才开。
//
//  过滤（尽量只在「像聊天」的时候才付出解码成本）
//  -----------------------------------------------
//    · 长度 2..200（直接读 Il2CppString.length，不转 UTF-8，最便宜的门）
//    · 纯数字 / 纯空白 / 单字符 丢弃
//    · UI 常用词黑名单（确定/取消/关闭/领取/…）
//    · 同一个字符串 8 秒内只记一次（用 64 位 FNV 哈希做键，不解码）
//    · 只有通过上面几关才 StringOf() 解码并写日志
//    · 写日志前还要 petitauth::Gate("chat") —— 没授权不产生数据
// ============================================================================
#include "PetitChatHook.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_set>

#include "Il2cppMini.h"
#include "PetitAuth.h"
#include "PetitCommon.h"
#include "PetitHook.h"

#define TAG "PetitChatHook"
namespace chathook {
namespace {

std::atomic<bool> g_installed{false};
std::atomic<bool> g_hooked{false};
std::atomic<bool> g_enabled{false};
std::atomic<unsigned long long> g_calls{0};
std::atomic<unsigned long long> g_kept{0};
std::atomic<long long> g_lastStatusMs{0};
std::atomic<int> g_stage{0};

const char *const kStages[] = {
        "未启动",
        "等待 il2cpp",
        "找不到 set_text 方法",
        "已挂钩子",
        "hook 失败",
        "il2cpp 导出不可用（本机隐藏了 il2cpp_*，聊天兜底不可用；Lua 通道照常）",
};

// ------------------------------------------------------------------ 去重表
// 只需记住「最近出现过什么」，所以用固定容量 + 环形淘汰，避免无界增长。
struct DedupRing {
    uint64_t key[256];
    long long at[256];
    int pos = 0;

    bool seen(uint64_t k, long long nowMs) {
        for (int i = 0; i < 256; i++) {
            if (key[i] == k && nowMs - at[i] < 8000) return true;
        }
        key[pos] = k;
        at[pos] = nowMs;
        pos = (pos + 1) & 255;
        return false;
    }
};

DedupRing g_dedup;
std::mutex g_logMtx;

long long now_ms_local() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long) ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

uint64_t fnv1a(const uint16_t *s, int n) {
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < n; i++) {
        h ^= (uint64_t) s[i];
        h *= 1099511628211ull;
    }
    return h;
}

// Il2CppString 布局（64 位）：Il2CppObject(16) + int32 length + uint16 chars[]
// 只读 length 不读内容 —— 这是最便宜的一道门。
int il2cpp_string_length(void *s) {
    if (!s) return 0;
    return *(int32_t *) ((uint8_t *) s + 16);
}

const uint16_t *il2cpp_string_chars(void *s) {
    return (const uint16_t *) ((uint8_t *) s + 20);
}

bool looks_like_ui_word(const char *s) {
    static const char *const kBlack[] = {
            "确定", "取消", "关闭", "领取", "返回", "购买", "使用", "背包",
            "确定要", "是否", "提示", "离开", "进入", "跳过", "开始", "结束",
            "OK", "Cancel", "Close", "Confirm", nullptr,
    };
    for (int i = 0; kBlack[i]; i++) {
        if (strcmp(s, kBlack[i]) == 0) return true;
    }
    return false;
}

void append_log(const char *text) {
    // 没授权就不产生聊天数据（与脚本同一个硬门槛）
    if (!petitauth::Gate("chat")) return;
    std::lock_guard<std::mutex> lk(g_logMtx);
    FILE *f = petit::Fopen("PetitChatLog.txt", "ab");
    if (!f) return;
    time_t t = time(nullptr);
    struct tm tmv{};
    localtime_r(&t, &tmv);
    char stamp[16];
    snprintf(stamp, sizeof(stamp), "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    fprintf(f, "[%s] #hook  hook: %s\n", stamp, text);
    fflush(f);
    fclose(f);
    g_kept.fetch_add(1);
    g_lastStatusMs = now_ms_local();
}

// ------------------------------------------------------------------ 钩子本体
// 签名：void set_text(Il2CppObject *this, Il2CppString *value)
void (*g_orig_text)(void *, void *) = nullptr;
void (*g_orig_tmp)(void *, void *, void *) = nullptr;   // TMP 可能多一个 bool 参数
bool g_tmpHasBool = false;

void hook_set_text(void *self, void *value) {
    g_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_enabled.load(std::memory_order_relaxed) && value) {
        const int n = il2cpp_string_length(value);
        if (n >= 2 && n <= 200) {
            const uint16_t *w = il2cpp_string_chars(value);
            const uint64_t h = fnv1a(w, n < 64 ? n : 64);
            if (!g_dedup.seen(h, now_ms_local())) {
                std::string s = il2::StringOf(value);
                if (!s.empty() && !looks_like_ui_word(s.c_str())) {
                    append_log(s.c_str());
                }
            }
        }
    }
    if (g_orig_text) g_orig_text(self, value);
}

void hook_set_text_tmp(void *self, void *value) {
    g_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_enabled.load(std::memory_order_relaxed) && value) {
        const int n = il2cpp_string_length(value);
        if (n >= 2 && n <= 200) {
            const uint16_t *w = il2cpp_string_chars(value);
            const uint64_t h = fnv1a(w, n < 64 ? n : 64);
            if (!g_dedup.seen(h, now_ms_local())) {
                std::string s = il2::StringOf(value);
                if (!s.empty() && !looks_like_ui_word(s.c_str())) append_log(s.c_str());
            }
        }
    }
    if (g_orig_tmp) g_orig_tmp(self, value, nullptr);
}

void write_status() {
    FILE *f = petit::OpenWrite("PetitChatHookStatus.txt");
    if (!f) return;
    fprintf(f, "installed=%d\nhooked=%d\nenabled=%d\nstage=%s\ncalls=%llu\nkept=%llu\n",
            g_installed.load() ? 1 : 0, g_hooked.load() ? 1 : 0, g_enabled.load() ? 1 : 0,
            kStages[g_stage.load()], g_calls.load(), g_kept.load());
    fclose(f);
    petit::CommitWrite("PetitChatHookStatus.txt");
}

// 解析并挂钩：UI.Text.set_text 与 TMPro 的 set_text 都试
bool try_hook() {
    if (!il2::Ready() && !il2::Init()) {
        static int once = 0;
        if (once++ < 3) {
            petit::Log("[ChatHook] il2cpp 未就绪（%s），继续等待", il2::LastError());
        }
        g_stage = 1;
        write_status();
        return false;
    }

    bool any = false;

    void *textKlass = il2::ClassAnywhere("UnityEngine.UI", "Text");
    if (textKlass) {
        void *mi = il2::Method(textKlass, "set_text", 1);
        void *fp = mi ? il2::MethodPtr(mi) : nullptr;
        if (fp) {
            const int rc = petithook::Hook(fp, (void *) &hook_set_text, (void **) &g_orig_text);
            petit::Log("[ChatHook] UnityEngine.UI.Text.set_text=%p hook=%d", fp, rc);
            if (rc == 0) any = true;
        }
    }

    void *tmpKlass = il2::ClassAnywhere("TMPro", "TextMeshProUGUI");
    if (!tmpKlass) tmpKlass = il2::ClassBySimpleName("TMP_Text", nullptr, nullptr);
    if (tmpKlass) {
        // TMP_Text.set_text(string) 是虚方法；先试 1 参，再试 2 参
        void *mi = il2::Method(tmpKlass, "set_text", 1);
        void *fp = mi ? il2::MethodPtr(mi) : nullptr;
        if (fp) {
            const int rc = petithook::Hook(fp, (void *) &hook_set_text_tmp, (void **) &g_orig_tmp);
            petit::Log("[ChatHook] TMPro.set_text=%p hook=%d", fp, rc);
            if (rc == 0) { any = true; g_tmpHasBool = false; }
        }
    }

    if (any) {
        g_hooked = true;
        g_stage = 3;
        petit::Log("[ChatHook] 聊天钩子已挂上（默认不记录，等面板/配置开启 enabled=1）");
    } else {
        g_stage = 2;
        static int once2 = 0;
        if (once2++ < 3) petit::Log("[ChatHook] 没找到 Text/TMP set_text 方法（%s）", il2::LastError());
    }
    write_status();
    return any;
}

void *worker(void *) {
    petit_name_thread("petit-chathook");
    g_installed = true;
    // 先看配置：默认关闭。用户要兜底才开，避免热路径开销。
    char buf[32];
    g_enabled = petit::ReadKV("PetitChatHook.cfg", "enabled", buf, sizeof(buf)) &&
                atoi(buf) != 0;
    // 即便关闭也先挂上（挂上后 enabled=0 只花一次判断），这样面板里开关即时生效
    g_stage = 1;
    petit::Log("[ChatHook] 工作线程启动：enabled=%d，开始等 il2cpp", g_enabled.load() ? 1 : 0);
    for (int i = 0; i < 300; i++) {           // 最多等 60 秒
        if (try_hook()) break;
        struct timespec ts{0, 200 * 1000 * 1000};
        nanosleep(&ts, nullptr);
    }
    if (!g_hooked.load()) {
        g_stage = 5;
        petit::Log("[ChatHook] il2cpp 60 秒内仍不可用（%s）：聊天兜底钩子停用；"
                   "聊天功能仍由 Lua 通道（PetitChatFull/PetitChatWatch）提供", il2::LastError());
        write_status();
    }
    // 后台心跳：刷新状态 + 读一次 enabled（面板切换即时生效，不用重启）
    for (;;) {
        struct timespec ts{3, 0};
        nanosleep(&ts, nullptr);
        if (petit::ReadKV("PetitChatHook.cfg", "enabled", buf, sizeof(buf))) {
            g_enabled = atoi(buf) != 0;
        }
        write_status();
    }
    return nullptr;
}

} // namespace

void Install() {
    bool expected = false;
    if (!g_installed.compare_exchange_strong(expected, true)) return;
    pthread_t th;
    if (pthread_create(&th, nullptr, worker, nullptr) == 0) pthread_detach(th);
}

bool Hooked() { return g_hooked.load(); }
unsigned long long Calls() { return g_calls.load(); }
unsigned long long Kept() { return g_kept.load(); }
const char *Stage() { return kStages[g_stage.load()]; }

} // namespace chathook
