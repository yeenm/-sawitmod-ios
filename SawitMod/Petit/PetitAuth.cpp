// ============================================================================
//  PetitAuth.cpp — 卡密验证实现（安卓）
//
//  与 PC 端 petit/all/PetitAuth.cpp 逐段对应：
//    https_post          -> petithttp::PostJson（JNI + HttpURLConnection）
//    verify_es256        -> ecdsa_p256_verify（同一份自包含实现，见 PetitEcdsa.h）
//    extract_ent         -> 同样按括号配对抠原始字节（重新序列化会破坏签名）
//    json_str            -> 同语义的小实现
//    cache_save          -> PetitAuth.cache（card|token + sha256 mac）
//    线程状态机          -> 同：登录 -> 取授权 -> 到期前续期 -> 失败即降级
//
//  设备码（hwid）：PC 用的是「盘序列号+CPU+MAC」；安卓用
//    ANDROID_ID + Build.FINGERPRINT/MODEL/BRAND + /proc/cpuinfo 的 hash，
//    并在缓存里留一份，保证同一台机器重装/重启后不变（与项目里
//    「设备ID稳定性修复报告」的结论一致）。
// ============================================================================
#include "PetitAuth.h"

#include "PetitCommon.h"
#include "PetitEcdsa.h"
#include "PetitHttp.h"
#include "EndpointObf.h"

#include <pthread.h>
#include <unistd.h>
#include <sys/sysctl.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#define TAG "PetitAuth"
#define LOGI(...) petit::Log("[Auth] " __VA_ARGS__)

namespace petitauth {
namespace {

// ------------------------------------------------------------------ 常量
constexpr const char *kAppCode = "XBGD";
constexpr const char *kClientVer = "1.0.0";
constexpr const char *kExpectKid = "dd39d7b16a510678";

// ---- 服务器基址（★ 源码和 .so 里都不出现明文）----
// 沿用「修复版本」项目那套已经跑熟的方案：EndPointObf.h 里存 XOR 密文，
// 运行时解码 —— 明文 host 既不在源码里，也不在 .so 的数据段里（strings 扫不到）。
// 取值优先级：
//   1) 设备上的 <工作目录>/PetitServer.cfg 里的 base=   （换服 / 切测试服，不用重打包）
//   2) 构建时注入的 PETIT_API_BASE                     （apibase.mk，可选）
//   3) EndpointObf.h 的密文                            （默认，编译期加密）
#ifndef PETIT_API_BASE
#define PETIT_API_BASE ""
#endif

std::string server_base() {
    static std::string cached;
    static std::once_flag once;
    std::call_once(once, [] {
        char buf[256] = {0};
        if (petit::ReadKV("PetitServer.cfg", "base", buf, sizeof(buf)) && buf[0]) {
            cached.assign(buf);                       // 1) 设备上覆盖
            LOGI("服务器基址：来自 PetitServer.cfg");
        } else if (PETIT_API_BASE[0]) {
            cached.assign(PETIT_API_BASE);            // 2) 构建时注入
            LOGI("服务器基址：来自构建期 PETIT_API_BASE");
        } else {
            cached = endpoint::Base();                // 3) 编译期密文
            LOGI("服务器基址：来自编译期密文（EndpointObf.h）");
        }
        while (!cached.empty() && cached.back() == '/') cached.pop_back();
        if (cached.empty()) {
            LOGI("未配置服务器地址：PetitServer.cfg / PETIT_API_BASE / 密文都为空");
        } else {
            LOGI("服务器基址已加载（%zu 字节，host 已隐藏）", cached.size());
        }
    });
    return cached;
}

// 服务器 ES256 公钥（与 PC 端完全同一把，kid=dd39d7b16a510678）
const BYTE kPubX[32] = {
        0xF2, 0x98, 0xFD, 0x68, 0xD8, 0x78, 0xE1, 0x37, 0x50, 0xD9, 0x6A, 0xF5, 0x12, 0x02, 0xCB, 0xA7,
        0x89, 0x0A, 0x8A, 0x7A, 0xA6, 0xB9, 0x38, 0x4B, 0x73, 0xE4, 0x9B, 0x96, 0x07, 0x57, 0x97, 0xA9
};
const BYTE kPubY[32] = {
        0x41, 0x06, 0x63, 0xA2, 0x5A, 0x54, 0x7B, 0x10, 0x68, 0xE5, 0x14, 0x34, 0x6C, 0x56, 0x08, 0xA0,
        0x1E, 0x97, 0x68, 0x0F, 0xE7, 0x0F, 0x64, 0x89, 0x25, 0x67, 0x2F, 0x54, 0x70, 0xC7, 0xA3, 0x57
};

constexpr int kMaxFeatures = 32;
constexpr size_t kNoticeMax = 4096;

struct AuthState {
    std::mutex mtx;
    std::atomic<int> state{AUTH_IDLE};
    std::atomic<bool> busy{false};
    std::atomic<bool> loginRequested{false};
    std::atomic<bool> logoutRequested{false};

    std::string card;
    std::string token;
    std::string hwid;
    std::string msg = "请输入卡密";
    std::string expiresAt;
    std::string entExpires;   // ent（授权令牌）自身有效期，不是卡到期
    std::string kmtype;
    std::string notice;
    bool keepStateOnFail = false;   // 后台补元数据时失败不打断界面状态
    bool metaTried = false;         // 补公告只尝试一次（否则会反复登录）

    std::string features[kMaxFeatures];
    int featureCount = 0;
    bool revoked = false;
    int tamperReports = 0;

    bool entValid = false;
    long long entIssuedMs = 0;
    long long entRefreshMs = 0;
    // ---- 防重放 / 防回滚 ----
    std::string lastNonce;              // 上次成功用掉的 nonce（客户端侧再挡一次重复）
    long long   entAcceptedAtMs = 0;     // 本次授权通过校验的单调时刻（算硬 TTL）
    long long   lastEntIssuedSec = 0;    // ent 里 iat 的上次值（回滚保护）
    int         hwidMismatch = 0;        // ent 绑定检查失败次数（用于上报）
};

AuthState g_a;
std::atomic<bool> g_threadStarted{false};

long long now_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long) ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

void alog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    petit::Log("[Auth] %s", buf);
}

// ------------------------------------------------------------------ 小 JSON
// 与 PC 的 json_str 同语义：找到 "key" 后取字符串值（支持 \\ 与 \" 转义）
bool json_str(const std::string &j, const char *key, std::string &out) {
    if (!key) return false;
    const std::string pat = std::string("\"") + key + "\"";
    size_t p = j.find(pat);
    if (p == std::string::npos) return false;
    p = j.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    p++;
    while (p < j.size() && (j[p] == ' ' || j[p] == '\t' || j[p] == '\n' || j[p] == '\r')) p++;
    if (p >= j.size() || j[p] != '"') return false;
    p++;
    std::string v;
    while (p < j.size()) {
        char c = j[p];
        if (c == '"') break;
        if (c == '\\' && p + 1 < j.size()) {
            char n = j[p + 1];
            switch (n) {
                case 'n': v += '\n'; break;
                case 'r': v += '\r'; break;
                case 't': v += '\t'; break;
                case '"': v += '"'; break;
                case '\\': v += '\\'; break;
                case '/': v += '/'; break;
                case 'u': {
                    if (p + 5 < j.size()) {
                        char hex[5] = {j[p + 2], j[p + 3], j[p + 4], j[p + 5], 0};
                        unsigned cp = (unsigned) strtoul(hex, nullptr, 16);
                        // BMP 之外不做完整转换，够用（服务器字段都是 ASCII/中文 BMP）
                        if (cp < 0x80) {
                            v += (char) cp;
                        } else if (cp < 0x800) {
                            v += (char) (0xC0 | (cp >> 6));
                            v += (char) (0x80 | (cp & 0x3F));
                        } else {
                            v += (char) (0xE0 | (cp >> 12));
                            v += (char) (0x80 | ((cp >> 6) & 0x3F));
                            v += (char) (0x80 | (cp & 0x3F));
                        }
                        p += 4;
                    }
                    break;
                }
                default: v += n; break;
            }
            p += 2;
            continue;
        }
        v += c;
        p++;
    }
    out = v;
    return true;
}

// 从响应里抠出 "ent":{...} 的**原始字节**（含大括号），签名就是签这段
bool extract_ent(const std::string &j, const char **start, size_t *len) {
    const std::string pat = "\"ent\"";
    size_t p = j.find(pat);
    if (p == std::string::npos) return false;
    p = j.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    p++;
    while (p < j.size() && j[p] != '{') p++;
    if (p >= j.size()) return false;
    const size_t begin = p;
    int depth = 0;
    bool inStr = false;
    for (; p < j.size(); p++) {
        const char c = j[p];
        if (inStr) {
            if (c == '\\') {
                p++;
                continue;
            }
            if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') {
            inStr = true;
            continue;
        }
        if (c == '{') depth++;
        else if (c == '}') {
            depth--;
            if (depth == 0) {
                *start = j.data() + begin;
                *len = p - begin + 1;
                return true;
            }
        }
    }
    return false;
}

bool hex_to_bytes(const std::string &hex, BYTE *out, size_t outCap, size_t *outLen) {
    if (hex.size() % 2 != 0) return false;
    const size_t n = hex.size() / 2;
    if (n > outCap) return false;
    for (size_t i = 0; i < n; i++) {
        auto hv = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int hi = hv(hex[i * 2]), lo = hv(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (BYTE) ((hi << 4) | lo);
    }
    if (outLen) *outLen = n;
    return true;
}

std::string sha256_hex(const std::string &s) {
    sha256_ctx c;
    BYTE d[32];
    sha256_init(&c);
    sha256_update(&c, s.data(), s.size());
    sha256_final(&c, d);
    static const char *kHex = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (int i = 0; i < 32; i++) {
        out += kHex[d[i] >> 4];
        out += kHex[d[i] & 0xF];
    }
    return out;
}

// ------------------------------------------------------------------ 设备码
std::string cpu_line() {
    char buf[256];
    size_t len = sizeof(buf);
    if (sysctlbyname("machdep.cpu.brand_string", buf, &len, nullptr, 0) == 0) return buf;
    len = sizeof(buf);
    if (sysctlbyname("hw.model", buf, &len, nullptr, 0) == 0) return buf;
    return "";
}

void ensure_hwid_locked() {
    if (!g_a.hwid.empty()) return;

    // 1) 缓存里的（重装/重启保持稳定）
    char buf[128];
    if (petit::ReadKV("PetitAuth.cache", "hwid", buf, sizeof(buf)) && buf[0] &&
        strlen(buf) >= 16) {
        g_a.hwid = buf;
        alog("hwid 来自缓存 %s", g_a.hwid.c_str());
        return;
    }

    // 2) 现算
    const std::string aid = petithttp::AndroidId();
    const std::string fp = petithttp::BuildField("FINGERPRINT");
    const std::string model = petithttp::BuildField("MODEL");
    const std::string brand = petithttp::BuildField("BRAND");
    const std::string dev = petithttp::BuildField("DEVICE");
    const std::string cpu = cpu_line();
    const std::string seed = "XBGD|" + aid + "|" + fp + "|" + model + "|" + brand + "|" + dev +
                             "|" + cpu;
    const std::string hex = sha256_hex(seed);
    std::string out;
    out.reserve(32);
    for (int i = 0; i < 32; i++) {
        char c = hex[i];
        if (c >= 'a' && c <= 'f') c = (char) (c - 'a' + 'A');
        out += c;
    }
    g_a.hwid = out;
    alog("hwid 现算 %s (androidId=%s model=%s)", g_a.hwid.c_str(), aid.c_str(), model.c_str());
}

// ------------------------------------------------------------------ 缓存
void cache_save_locked() {
    // 打码卡密（含 '*'）绝不能落盘 —— 落盘等于把「免重登」弄坏
    if (g_a.card.find('*') != std::string::npos) {
        petit::Log("[Auth] 跳过写缓存：卡密是打码的（防止把自动登录弄坏）");
        return;
    }
    FILE *f = petit::OpenWrite("PetitAuth.cache");
    if (!f) return;
    const std::string plain = g_a.card + "|" + g_a.token;
    fprintf(f, "hwid=%s\n", g_a.hwid.c_str());
    fprintf(f, "card=%s\n", g_a.card.c_str());
    fprintf(f, "token=%s\n", g_a.token.c_str());
    fprintf(f, "mac=%s\n", sha256_hex(plain + g_a.hwid).c_str());
    // ★ 到期时间 / 卡类型 / 服务器公告只来自 login 响应；自动登录走「缓存 token + ent」，
    //   不经过 login，不落盘的话重启后面板就"没有到期时间、没有公告"。
    fprintf(f, "expires=%s\n", g_a.expiresAt.c_str());
    fprintf(f, "kmtype=%s\n", g_a.kmtype.c_str());
    fprintf(f, "ent_expires=%s\n", g_a.entExpires.c_str());
    {
        std::string one = g_a.notice;
        for (size_t i = 0; i < one.size(); i++)
            if (one[i] == '\n' || one[i] == '\r') one[i] = ' ';
        fprintf(f, "notice=%s\n", one.c_str());
    }
    fclose(f);
    petit::CommitWrite("PetitAuth.cache");
}

void cache_load() {
    std::lock_guard<std::mutex> lk(g_a.mtx);
    char buf[256];
    ensure_hwid_locked();
    // 优先用单独保存的卡密（面板输入即落盘，最可靠）
    if (petit::ReadKV("PetitCard.txt", "card", buf, sizeof(buf)) && buf[0]) {
        g_a.card = buf;
    } else if (petit::ReadKV("PetitAuth.cache", "card", buf, sizeof(buf)) && buf[0]) {
        g_a.card = buf;
    } else if (petit::ReadKV("PetitAuth.cfg", "card", buf, sizeof(buf)) && buf[0]) {
        g_a.card = buf;
    }
    // 缓存 mac 校验失败就当没有缓存（不参与授权判定，只影响免重登便利性）
    char tok[256] = {0}, mac[128] = {0};
    if (petit::ReadKV("PetitAuth.cache", "token", tok, sizeof(tok)) &&
        petit::ReadKV("PetitAuth.cache", "mac", mac, sizeof(mac))) {
        const std::string expect = sha256_hex(std::string(g_a.card) + "|" + tok + g_a.hwid);
        if (expect == mac) g_a.token = tok;
    }
    // ★ 恢复 login 才有的元数据（自动登录不会重新拉，界面否则是空的）
    {
        char mb[256] = {0};
        if (petit::ReadKV("PetitAuth.cache", "expires", mb, sizeof(mb)) && mb[0])
            g_a.expiresAt = mb;
        if (petit::ReadKV("PetitAuth.cache", "kmtype", mb, sizeof(mb)) && mb[0])
            g_a.kmtype = mb;
        if (petit::ReadKV("PetitAuth.cache", "ent_expires", mb, sizeof(mb)) && mb[0])
            g_a.entExpires = mb;
        static char nb[2048];
        memset(nb, 0, sizeof(nb));
        if (petit::ReadKV("PetitAuth.cache", "notice", nb, sizeof(nb)) && nb[0])
            g_a.notice = nb;
    }
    // PC 端有 token 就不自动重登（避免多设备互踢），这里保持同策略：只回填卡密
    alog("缓存载入 card=%s token=%s", g_a.card.c_str(), g_a.token.empty() ? "-" : "有");
}

// ------------------------------------------------------------------ 状态
void set_state(int st, const std::string &msg) {
    std::lock_guard<std::mutex> lk(g_a.mtx);
    // 后台「补元数据」登录：失败时保持原状态（已授权就是已授权，别把用户吓一跳）
    if (g_a.keepStateOnFail && st != AUTH_OK) {
        alog("state=%d msg=%s（后台补元数据，忽略失败）", st, msg.c_str());
        if (st != AUTH_WORKING) g_a.keepStateOnFail = false;
        return;
    }
    if (st == AUTH_OK) g_a.keepStateOnFail = false;
    g_a.state = st;
    g_a.msg = msg;
    alog("state=%d msg=%s", st, msg.c_str());
}

void write_status_locked() {
    FILE *f = petit::OpenWrite("PetitAuthStatus.txt");
    if (!f) return;
    fprintf(f, "state=%d\n", g_a.state.load());
    fprintf(f, "msg=%s\n", g_a.msg.c_str());
    fprintf(f, "card=%s\n", g_a.card.c_str());
    fprintf(f, "hwid=%s\n", g_a.hwid.c_str());
    fprintf(f, "expires=%s\n", g_a.expiresAt.c_str());
    fprintf(f, "kmtype=%s\n", g_a.kmtype.c_str());

    fprintf(f, "ent_expires=%s\n", g_a.entExpires.c_str());
    fprintf(f, "revoked=%d\n", g_a.revoked ? 1 : 0);
    fprintf(f, "features=%d\n", g_a.featureCount);
    for (int i = 0; i < g_a.featureCount; i++) {
        fprintf(f, "feat_%d=%s\n", i, g_a.features[i].c_str());
    }
    fclose(f);
    petit::CommitWrite("PetitAuthStatus.txt");
}

// ------------------------------------------------------------------ 网络
int https_post(const std::string &path, const std::string &body, std::string *resp,
               std::string *err) {
    const std::string base = server_base();
    if (base.empty()) {
        // 地址没配：明确报错，别让调用方以为"服务器没响应"
        if (err) *err = "server base not configured (apibase.mk / PetitServer.cfg)";
        LOGI("https_post 跳过：服务器基址为空（%s）", path.c_str());
        return -1;
    }
    const std::string url = base + path;
    std::string errLocal;
    const int code = petithttp::PostJson(url, body, resp, &errLocal);
    if (err) *err = errLocal;
    return code;
}

// ------------------------------------------------------------------ 验签
// base64 / base64url 解码（服务器 sig 是 base64，PC 端用 b64_decode）
bool b64_decode(const std::string &in, BYTE *out, size_t outCap, size_t *outLen) {
    static signed char tab[256];
    static bool init = false;
    if (!init) {
        for (int i = 0; i < 256; i++) tab[i] = -1;
        const char *a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; i++) tab[(unsigned char) a[i]] = (signed char) i;
        tab[(unsigned char) '-'] = 62;   // base64url
        tab[(unsigned char) '_'] = 63;
        init = true;
    }
    size_t n = 0, acc = 0;
    int bits = 0;
    for (char ch: in) {
        if (ch == '=' || ch == '\n' || ch == '\r' || ch == ' ') continue;
        const int v = tab[(unsigned char) ch];
        if (v < 0) return false;
        acc = (acc << 6) | (size_t) v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= outCap) return false;
            out[n++] = (BYTE) ((acc >> bits) & 0xFF);
        }
    }
    if (outLen) *outLen = n;
    return true;
}

bool verify_es256(const char *msg, size_t len, const std::string &sigB64) {
    BYTE sig[64];
    size_t sigLen = 0;
    // 服务器下发的是 base64（PC 端 b64_decode）。这里兼容三种写法：
    //   base64 / base64url / hex（历史版本）—— 哪种解出 64 字节就用哪种。
    if (!b64_decode(sigB64, sig, sizeof(sig), &sigLen) || sigLen != 64) {
        size_t hexLen = 0;
        BYTE hexSig[64];
        if (hex_to_bytes(sigB64, hexSig, sizeof(hexSig), &hexLen) && hexLen == 64) {
            memcpy(sig, hexSig, 64);
            sigLen = 64;
            alog("verify: 用 hex 解出签名");
        } else {
            alog("verify: 签名解码失败（b64Len=%d hexLen=%d rawLen=%d）", (int) sigLen,
                 (int) hexLen, (int) sigB64.size());
            return false;
        }
    }
    const int ok = ecdsa_p256_verify(kPubX, kPubY, sig, (const BYTE *) msg, len);
    alog("verify: ecdsa_p256_verify -> %d (msgLen=%d sigLen=%d)", ok, (int) len, (int) sigLen);
    // 诊断：把 ent 原文前 700 字节打出来（不含敏感 token，只有卡号打码/features/nonce）
    {
        static std::atomic<int> once{0};
        if (once.fetch_add(1) < 3) alog("ent 原文: %.*s", (int) (len > 700 ? 700 : len), msg);
    }
    return ok == 1;
}

// ------------------------------------------------------------------ 解析功能位
void parse_features_locked(const char *ent, size_t len) {
    const std::string j(ent, len);
    g_a.featureCount = 0;
    for (auto &f: g_a.features) f.clear();

    size_t p = j.find("\"features\"");
    if (p != std::string::npos) {
        p = j.find('[', p);
        const size_t e = (p == std::string::npos) ? std::string::npos : j.find(']', p);
        if (p != std::string::npos && e != std::string::npos) {
            size_t q = p + 1;
            while (q < e && g_a.featureCount < kMaxFeatures) {
                const size_t b = j.find('"', q);
                if (b == std::string::npos || b >= e) break;
                const size_t c = j.find('"', b + 1);
                if (c == std::string::npos || c > e) break;
                g_a.features[g_a.featureCount++] = j.substr(b + 1, c - b - 1);
                q = c + 1;
            }
        }
    }

    // revoked 必须精确读 "revoked": 后面的值（PC 端踩过整段搜索 "true" 的坑）
    g_a.revoked = false;
    size_t rv = j.find("\"revoked\"");
    if (rv != std::string::npos) {
        size_t c = j.find(':', rv);
        if (c != std::string::npos) {
            c++;
            while (c < j.size() && (j[c] == ' ' || j[c] == '\t')) c++;
            if (j.compare(c, 4, "true") == 0) g_a.revoked = true;
        }
    }
    if (g_a.revoked) {
        g_a.featureCount = 0;
        for (auto &f: g_a.features) f.clear();
    }
    alog("功能位 %d 个 revoked=%d", g_a.featureCount, g_a.revoked ? 1 : 0);
    for (int i = 0; i < g_a.featureCount; i++) alog("  feat %s", g_a.features[i].c_str());
}

// ------------------------------------------------------------------ 登录
bool do_login() {
    std::string card, hwid;
    {
        std::lock_guard<std::mutex> lk(g_a.mtx);
        ensure_hwid_locked();
        card = g_a.card;
        hwid = g_a.hwid;
    }
    if (card.empty()) {
        set_state(AUTH_IDLE, "请输入卡密");
        return false;
    }

    char body[512];
    snprintf(body, sizeof(body),
             "{\"card\":\"%s\",\"hwid\":\"%s\",\"version\":\"%s\",\"app\":\"%s\"}",
             card.c_str(), hwid.c_str(), kClientVer, kAppCode);
    std::string resp, err;
    const int st = https_post("/api/pc/login", body, &resp, &err);
    alog("login http=%d err=%s", st, err.c_str());

    if (st != 200) {
        std::string code, error;
        json_str(resp, "code", code);
        json_str(resp, "error", error);
        std::string why = "网络错误";
        if (st == -1) why = err.empty() ? "无法连接服务器" : err;
        else if (st == 403) {
            if (code == "LICENSE_NOT_FOUND") why = "卡密不存在";
            else if (code == "LICENSE_DISABLED") why = "卡密已被禁用";
            else if (code == "LICENSE_EXPIRED") why = "卡密已到期";
            else if (code == "DEVICE_LIMIT") why = "设备数超限，请联系管理员解绑";
            else if (code == "KICKED") why = "已被管理员踢下线，请重新登录";
            else if (code == "WRONG_APP") why = "这张卡不属于星布谷地";
            else if (code == "APP_NOT_FOUND") why = "客户端版本过旧，请更新";
            else if (code == "APP_DISABLED") why = "该应用已停用";
            else why = code.empty() ? "登录被拒绝" : code;
        } else if (st >= 500) why = "服务器繁忙，请稍后重试";
        else why = code.empty() ? (err.empty() ? "登录失败" : err) : code;
        set_state(AUTH_FAILED, why);
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(g_a.mtx);
        std::string tok;
        if (json_str(resp, "token", tok)) g_a.token = tok;
        // 响应里 expiresAt 出现两次：session 的在前，card 的在后 —— 必须从 "card": 往后找
        const size_t cardPos = resp.find("\"card\":");
        const std::string tail =
                (cardPos == std::string::npos) ? resp : resp.substr(cardPos);
        std::string ex, km;
        if (json_str(tail, "expiresAt", ex)) g_a.expiresAt = ex;
        if (json_str(tail, "kmtypeText", km)) g_a.kmtype = km;
        std::string nt;
        if (json_str(resp, "noticeText", nt)) {
            g_a.notice = nt.substr(0, kNoticeMax);
            // 诊断：公告原始片段 + 解析后前 24 字节 hex（判断是 UTF-8 / 转义 / 别的编码）
            if (nt.empty()) {
                alog("notice: 服务器没下发 noticeText");
            } else {
                char hex[3 * 26] = {0};
                const size_t hn = nt.size() < 24 ? nt.size() : 24;
                for (size_t i = 0; i < hn; i++) snprintf(hex + i * 3, 4, "%02X ", (unsigned char) nt[i]);
                alog("notice: len=%d hex=%s text=%.*s", (int) nt.size(), hex, (int) (nt.size() > 80 ? 80 : nt.size()), nt.c_str());
                const size_t np = resp.find("noticeText");
                if (np != std::string::npos)
                    alog("notice 原始 JSON: %.*s", 200, resp.c_str() + np);
            }
        } else {
            alog("notice: login 响应里没有 noticeText 字段");
        }
        cache_save_locked();
    }
    set_state(AUTH_OK, "登录成功");
    return true;
}

// ------------------------------------------------------------------ 取授权
bool do_entitle() {
    std::string card, hwid;
    {
        std::lock_guard<std::mutex> lk(g_a.mtx);
        card = g_a.card;
        hwid = g_a.hwid;
    }
    if (card.empty()) return false;

    // 1) nonce
    char body[768];
    snprintf(body, sizeof(body), "{\"card\":\"%s\",\"hwid\":\"%s\"}", card.c_str(), hwid.c_str());
    std::string resp, err;
    int st = https_post("/api/pc/anticheat/challenge", body, &resp, &err);
    alog("challenge http=%d", st);
    if (st != 200) {
        if (st == 403) {
            std::string code;
            json_str(resp, "code", code);
            set_state(AUTH_FAILED, code.empty() ? "授权已失效" : code);
        }
        return false;
    }
    std::string nonce;
    if (!json_str(resp, "nonce", nonce) || nonce.empty()) {
        alog("challenge: 没有 nonce");
        return false;
    }

    // 2) entitlement
    snprintf(body, sizeof(body),
             "{\"card\":\"%s\",\"hwid\":\"%s\",\"nonce\":\"%s\",\"version\":\"%s\"}",
             card.c_str(), hwid.c_str(), nonce.c_str(), kClientVer);
    resp.clear();
    st = https_post("/api/pc/anticheat/entitle", body, &resp, &err);
    alog("entitle http=%d", st);
    if (st != 200) {
        if (st == 403 || st == 409) {
            std::string code;
            json_str(resp, "code", code);
            set_state(AUTH_FAILED, code.empty() ? "授权已失效" : code);
        }
        return false;
    }

    // 3) ent / sig / kid
    const char *ent = nullptr;
    size_t entLen = 0;
    if (!extract_ent(resp, &ent, &entLen)) {
        alog("entitle: 定位不到 ent");
        return false;
    }
    std::string sig, kid;
    json_str(resp, "sig", sig);
    json_str(resp, "kid", kid);
    if (kid != kExpectKid) {
        alog("kid 不匹配 got=%s", kid.c_str());
        return false;
    }

    // 4) 验签（失败 = 假面板/改包）
    if (!verify_es256(ent, entLen, sig)) {
        set_state(AUTH_FAILED, "服务器响应签名无效");
        std::lock_guard<std::mutex> lk(g_a.mtx);
        g_a.revoked = true;
        g_a.featureCount = 0;
        // 注意：验签失败**暂不自动上报篡改**。
        // 服务器对 /attest 累计 3 次就会吊销卡，联调期验签实现有 bug 会直接把用户的卡刷掉。
        // 等验签在真机稳定后，把下面的开关打开（PETIT_ATTEST_ON_SIGFAIL=1）即可恢复 PC 行为。
        static const bool kReportSigFail = (getenv("PETIT_ATTEST_ON_SIGFAIL") != nullptr);
        if (kReportSigFail) {
            g_a.tamperReports++;
            petit::Log("[Auth] 验签失败已计数（tamperReports=%d），稍后上报", g_a.tamperReports);
        } else {
            petit::Log("[Auth] 验签失败：本地拒绝，但不上报篡改（保护卡密，见注释）");
        }
        return false;
    }

    // 4.5) 绑定校验 —— 防「抄别人的授权」「抄自己旧的响应」
    //   ent 是签名过的，所以里面写的 hwid/card/nonce 都可信；
    //   只要和本次请求不一致，就说明这不是给本机本卡本次签发的授权。
    {
        const std::string entStr(ent, entLen);
        std::string entHwid, entCard, entNonce, iatStr;
        if (json_str(entStr, "hwid", entHwid) && !entHwid.empty() && entHwid != hwid) {
            std::lock_guard<std::mutex> lk(g_a.mtx);
            g_a.hwidMismatch++;
            g_a.revoked = true;
            g_a.featureCount = 0;
            petit::Log("[Auth] ent 绑定的是别人的机器（%s != %s），拒绝", entHwid.c_str(),
                       hwid.c_str());
            return false;
        }
        // 卡号比对：服务器在 ent 里把卡号做了打码（形如 TK-W****HJZR），
        // 所以不能直接 strcmp，要按 '*' 通配比对（星号位置任意），并且忽略大小写。
        if (json_str(entStr, "card", entCard) && !entCard.empty()) {
            // 服务器在 ent 里打码卡号，打码后**长度会变**（TK-WGHV-KTKP-DGY8-HJZR -> TK-W****HJZR），
            // 所以只比对 '*' 之前的可见前缀和 '*' 之后的可见后缀；中间隐去部分不参与比较。
            // 真正的防重放靠 hwid + nonce 两处精确绑定，卡号这里只做辅助校验。
            const size_t star1 = entCard.find('*');
            const size_t star2 = entCard.rfind('*');
            bool same = true;
            if (star1 == std::string::npos) {
                same = (entCard.size() == card.size());
                for (size_t i = 0; same && i < card.size(); i++)
                    same = (toupper((unsigned char) entCard[i]) == toupper((unsigned char) card[i]));
            } else {
                const std::string pre = entCard.substr(0, star1);
                const std::string suf = (star2 + 1 < entCard.size())
                                            ? entCard.substr(star2 + 1)
                                            : std::string();
                if (pre.size() > card.size()) same = false;
                for (size_t i = 0; same && i < pre.size(); i++)
                    same = (toupper((unsigned char) pre[i]) == toupper((unsigned char) card[i]));
                if (same && suf.size() <= card.size()) {
                    const size_t off = card.size() - suf.size();
                    for (size_t i = 0; i < suf.size(); i++)
                        if (toupper((unsigned char) suf[i]) != toupper((unsigned char) card[off + i])) {
                            same = false;
                            break;
                        }
                } else if (suf.size() > card.size()) {
                    same = false;
                }
            }
            if (!same) {
                std::lock_guard<std::mutex> lk(g_a.mtx);
                g_a.revoked = true;
                g_a.featureCount = 0;
                petit::Log("[Auth] ent 绑定的卡号与本机卡不符（ent=%s len=%d, ours=%s len=%d），拒绝",
                           entCard.c_str(), (int) entCard.size(), card.c_str(), (int) card.size());
                return false;
            }
            petit::Log("[Auth] 卡号绑定校验通过（ent=%s）", entCard.c_str());
    {
        // 授权通过 = 这张卡确实有效 -> 立刻把 card+token 刷进缓存（重启免重登）
        std::lock_guard<std::mutex> lk(g_a.mtx);
        // ★ 千万别用 ent 里的 entCard 覆盖：服务器下发的卡号是**打码**的
        //   （SWT-****8ZY3），存进去以后重启就没法自动登录了。
        //   只有在内存里根本没有卡密时，才把 entCard 当作最坏情况的占位。
        if (g_a.card.empty() && !entCard.empty() && entCard.find('*') == std::string::npos)
            g_a.card = entCard;
        cache_save_locked();
        // 自动登录路径拿不到服务器公告（noticeText 只在 login 响应里）：
        // 没公告就排队一次「后台补元数据」登录，成功即写入，失败不改界面状态。
        if (g_a.notice.empty() && !g_a.metaTried && !g_a.loginRequested.load()) {
            g_a.metaTried = true;          // 只试一次：服务器没公告就是没公告，别反复登录
            g_a.keepStateOnFail = true;
            g_a.loginRequested = true;
            alog("公告为空 -> 后台登录补齐一次（失败不影响已授权状态）");
        }
        FILE *cf = petit::OpenWrite("PetitCard.txt");
        if (cf) {
            fprintf(cf, "card=%s\n", g_a.card.c_str());
            fclose(cf);
            petit::CommitWrite("PetitCard.txt");
        }
    }
        }
        if (json_str(entStr, "nonce", entNonce) && !entNonce.empty() && entNonce != nonce) {
            std::lock_guard<std::mutex> lk(g_a.mtx);
            g_a.revoked = true;
            g_a.featureCount = 0;
            petit::Log("[Auth] ent 里的 nonce 与本次 challenge 不一致（疑似重放），拒绝");
            return false;
        }
    }

    // 5) 解析功能位 + 防重放/回滚记账
    {
        std::lock_guard<std::mutex> lk(g_a.mtx);
        // 5.1 客户端侧再挡一次 nonce 复用（服务器侧是 2 分钟 TTL + 用后作废）
        if (!g_a.lastNonce.empty() && g_a.lastNonce == nonce) {
            petit::Log("[Auth] nonce 复用（%s），疑似重放，拒绝", nonce.c_str());
            g_a.revoked = true;
            g_a.featureCount = 0;
            return false;
        }
        // 5.2 iat 回滚保护：比上次更旧的授权不认
        const std::string entStr(ent, entLen);
        std::string iatStr;
        if (json_str(entStr, "iat", iatStr)) {
            const long long iat = (long long) strtoll(iatStr.c_str(), nullptr, 10);
            if (iat > 0 && g_a.lastEntIssuedSec > 0 && iat < g_a.lastEntIssuedSec) {
                petit::Log("[Auth] ent iat 回滚（%lld < %lld），疑似重放，拒绝", iat,
                           g_a.lastEntIssuedSec);
                g_a.revoked = true;
                g_a.featureCount = 0;
                return false;
            }
            if (iat > 0) g_a.lastEntIssuedSec = iat;
        }
        g_a.lastNonce = nonce;

        parse_features_locked(ent, entLen);
        // 只走 entitle（带缓存 token）时不会有 login 响应，到期/套餐从 ent 里补，
        // 否则面板「到期/类型」两行永远是空的（真机看到过）。
        {
            std::string ex, plan;
            // ent 里的 expiresAt 是**令牌**有效期（约 10 分钟），不是卡到期；
            // 卡到期只来自 login 响应的 card.expiresAt。两者分开存、分开显示。
            if (json_str(entStr, "expiresAt", ex) && !ex.empty()) {
                g_a.entExpires = ex;
                if (g_a.expiresAt.empty()) g_a.expiresAt = ex;   // 没走 login 时先用它占位
            }
            if (json_str(entStr, "plan", plan) && !plan.empty()) g_a.kmtype = plan;
            std::string perm;
            if (json_str(entStr, "permanent", perm) && perm == "true") g_a.kmtype = "永久卡";
        }
        g_a.entValid = true;
        g_a.entIssuedMs = now_ms();
        g_a.entAcceptedAtMs = g_a.entIssuedMs;
        g_a.entRefreshMs = g_a.entIssuedMs + 60LL * 1000LL;   // 服务器 TTL 10 分钟，这里 1 分钟续一次
        write_status_locked();
    }
    bool revoked = false;
    {
        std::lock_guard<std::mutex> lk(g_a.mtx);
        revoked = g_a.revoked;
    }
    set_state(revoked ? AUTH_REVOKED : AUTH_OK, revoked ? "授权已被服务器吊销" : "已授权");
    return true;
}

// ------------------------------------------------------------------ 篡改上报
void do_attest(bool trusted, const char *detail) {
    std::string card, hwid;
    {
        std::lock_guard<std::mutex> lk(g_a.mtx);
        card = g_a.card;
        hwid = g_a.hwid;
    }
    if (card.empty()) return;
    char body[768];
    snprintf(body, sizeof(body),
             "{\"card\":\"%s\",\"hwid\":\"%s\",\"trusted\":%s,\"detail\":\"%s\"}",
             card.c_str(), hwid.c_str(), trusted ? "true" : "false", detail ? detail : "");
    std::string resp;
    const int st = https_post("/api/pc/anticheat/attest", body, &resp, nullptr);
    alog("attest http=%d trusted=%d", st, trusted ? 1 : 0);
}

// ------------------------------------------------------------------ 线程
void *worker(void *) {
    petit_name_thread("petit-auth");
    // zygisk 在 Application 初始化之前就 dlopen 本库，那时 /sdcard 还没挂进命名空间，
    // 于是 cache_load() 会去一个不可写/错误的目录找 PetitAuth.cache，卡密读不到
    // （真机现象：缓存里明明有卡，面板却一直「未填写」，永远不自动登录）。
    // 这里等进程起来后重新解析工作目录，再重读一次缓存。
    petit::SelfTest("auth-start");
    cache_load();
    petit::InitDir();
    cache_load();
    alog("验证线程启动 hwid=%s card=%s", Hwid(), Card());

    bool feated = false;
    for (;;) {
        usleep(500 * 1000);

        if (g_a.logoutRequested.exchange(false)) {
            std::lock_guard<std::mutex> lk(g_a.mtx);
            g_a.token.clear();
            g_a.featureCount = 0;
            for (auto &f: g_a.features) f.clear();
            g_a.entValid = false;
            g_a.state = AUTH_IDLE;
            g_a.msg = "已退出";
            cache_save_locked();
            write_status_locked();
            continue;
        }

        const bool wantLogin = g_a.loginRequested.exchange(false);
        const int st = g_a.state.load();

        if (g_a.busy.exchange(true)) continue;
        do {
            // 只要「有卡密」就一定要把授权（entitle）跑出来 ——
            // 之前这里要求 token 为空才登录，结果带 token 启动时状态停在 IDLE，
            // 既不登录也不取授权，面板永远「未登录」、功能位永远是 0（真机踩到）。
            if (wantLogin || st == AUTH_WORKING || (st == AUTH_IDLE && !g_a.card.empty())) {
                bool ok = false;
                if (!g_a.token.empty()) {
                    // 有 token 先直接续授权（challenge/entitle 只认 card+hwid，不吃 token）
                    ok = do_entitle();
                    if (ok) alog("用缓存 token 直接续授权成功");
                    else alog("缓存 token 续授权失败 -> 重新登录");
                }
                if (!ok) {
                    ok = do_login();
                    if (ok) ok = do_entitle();
                }
                if (!ok) g_a.state = AUTH_FAILED;
                g_a.busy = false;
                break;
            }
            if (st == AUTH_OK || st == AUTH_REVOKED) {
                const long long due = g_a.entRefreshMs;
                if (due != 0 && now_ms() >= due) {
                    alog("到期续期");
                    if (!do_entitle()) {
                        alog("续期失败 -> 重新登录");
                        if (do_login()) do_entitle();
                    } else if (!feated) {
                        feated = true;
                    }
                }
            }
        } while (false);
        g_a.busy = false;

        // 每轮都跑一次安全看门狗：硬 TTL 到期 / 被吊销 → 立刻清功能位
        Watchdog();

        {
            std::lock_guard<std::mutex> lk(g_a.mtx);
            write_status_locked();
        }
    }
    return nullptr;
}

} // namespace

// ============================================================================
//  对外接口
// ============================================================================
void Install() {
    bool expected = false;
    if (!g_threadStarted.compare_exchange_strong(expected, true)) return;
    pthread_t th;
    if (pthread_create(&th, nullptr, worker, nullptr) == 0) pthread_detach(th);
    else g_threadStarted = false;
}

void Tick() {
    std::lock_guard<std::mutex> lk(g_a.mtx);
    write_status_locked();
}

int State() { return g_a.state.load(); }
bool Busy() { return g_a.busy.load(); }

const char *Message() {
    static thread_local char buf[256];
    std::lock_guard<std::mutex> lk(g_a.mtx);
    snprintf(buf, sizeof(buf), "%s", g_a.msg.c_str());
    return buf;
}

const char *Card() {
    static thread_local char buf[128];
    std::lock_guard<std::mutex> lk(g_a.mtx);
    snprintf(buf, sizeof(buf), "%s", g_a.card.c_str());
    return buf;
}

const char *ExpiresAt() {
    static thread_local char buf[64];
    std::lock_guard<std::mutex> lk(g_a.mtx);
    snprintf(buf, sizeof(buf), "%s", g_a.expiresAt.c_str());
    return buf;
}

const char *KmType() {
    static thread_local char buf[64];
    std::lock_guard<std::mutex> lk(g_a.mtx);
    snprintf(buf, sizeof(buf), "%s", g_a.kmtype.c_str());
    return buf;
}

const char *Notice() {
    static thread_local char buf[512];
    std::lock_guard<std::mutex> lk(g_a.mtx);
    snprintf(buf, sizeof(buf), "%s", g_a.notice.c_str());
    return buf;
}

const char *Hwid() {
    static thread_local char buf[64];
    std::lock_guard<std::mutex> lk(g_a.mtx);
    ensure_hwid_locked();
    snprintf(buf, sizeof(buf), "%s", g_a.hwid.c_str());
    return buf;
}

void SetCard(const char *card) {
    std::lock_guard<std::mutex> lk(g_a.mtx);
    g_a.card = card ? card : "";
    g_a.msg = "卡密已填写，点登录";
    write_status_locked();
    // ★ 立刻落盘：面板输入/登录成功都要能"下次自动带出来"，
    //   否则重装/重启后又得手输一遍（用户反馈过）。
    if (card && card[0]) {
        FILE *cf = petit::OpenWrite("PetitCard.txt");
        if (cf) {
            fprintf(cf, "card=%s\n", card);
            fclose(cf);
            petit::CommitWrite("PetitCard.txt");
        }
    }

}

void RequestLogin() {
    {
        std::lock_guard<std::mutex> lk(g_a.mtx);
        g_a.state = AUTH_WORKING;
        g_a.msg = "登录中…";
    }
    g_a.loginRequested = true;
    Install();
}

void Relogin() {
    {
        std::lock_guard<std::mutex> lk(g_a.mtx);
        g_a.token.clear();
        g_a.state = AUTH_WORKING;
        g_a.msg = "重新登录中…";
    }
    g_a.loginRequested = true;
}

void Logout() { g_a.logoutRequested = true; }

// ---- 写死的功能门槛（fail-closed）----
// 注意：这里**不读任何本地文件**。功能位只可能来自签名过的 ent，
// 所以改 PetitAuth.cache / PetitAuthStatus.txt / 内存补丁都不可能解锁功能。
bool IsOk() {
    std::lock_guard<std::mutex> lk(g_a.mtx);
    if (g_a.state.load() != AUTH_OK) return false;
    if (g_a.revoked) return false;
    if (!g_a.entValid) return false;
    // 硬 TTL：超过 20 分钟没成功续期就视为掉线（防「拔网线冻结旧授权」）
    if (g_a.entAcceptedAtMs <= 0) return false;
    if (now_ms() - g_a.entAcceptedAtMs > kEntHardTtlMs) return false;
    return true;
}

bool Gate(const char *name) {
    if (!name || !name[0]) return false;
    if (!IsOk()) return false;
    std::lock_guard<std::mutex> lk(g_a.mtx);
    for (int i = 0; i < g_a.featureCount; i++) {
        if (g_a.features[i] == name) return true;
    }
    return false;
}

bool AnyFeature() {
    if (!IsOk()) return false;
    std::lock_guard<std::mutex> lk(g_a.mtx);
    return g_a.featureCount > 0;
}

int FeatureCount() {
    std::lock_guard<std::mutex> lk(g_a.mtx);
    return g_a.featureCount;
}

const char *Feature(int i) {
    static thread_local char buf[40];
    std::lock_guard<std::mutex> lk(g_a.mtx);
    if (i < 0 || i >= g_a.featureCount) return "";
    snprintf(buf, sizeof(buf), "%s", g_a.features[i].c_str());
    return buf;
}

// 看门狗：授权过期 / 硬 TTL 到期 / 被吊销时，清空功能位并把状态切到失败
void Watchdog() {
    bool lost = false;
    std::string why;
    {
        std::lock_guard<std::mutex> lk(g_a.mtx);
        if (g_a.state.load() == AUTH_OK) {
            if (g_a.revoked) {
                lost = true;
                why = "授权已被服务器吊销";
            } else if (!g_a.entValid) {
                lost = true;
                why = "授权未生效";
            } else if (g_a.entAcceptedAtMs > 0 &&
                       now_ms() - g_a.entAcceptedAtMs > kEntHardTtlMs) {
                lost = true;
                why = "授权需联网续期（超过 20 分钟未刷新）";
            }
        }
    }
    if (lost) {
        g_a.state = AUTH_FAILED;
        g_a.entValid = false;
        {
            std::lock_guard<std::mutex> lk(g_a.mtx);
            g_a.featureCount = 0;
            for (auto &f: g_a.features) f.clear();
            g_a.msg = why;
            write_status_locked();
        }
        petit::Log("[Auth] 看门狗：%s（功能位已清空）", why.c_str());
    }
}

void StatusLine(char *out, unsigned cap) {
    if (!out || !cap) return;
    std::lock_guard<std::mutex> lk(g_a.mtx);
    static const char *kNames[] = {"未登录", "登录中", "已授权", "失败", "到期", "已吊销"};
    const int st = g_a.state.load();
    const char *nm = (st >= 0 && st <= 5) ? kNames[st] : "?";
    snprintf(out, cap, "%s · %s · 功能位 %d · 到期 %s", nm, g_a.msg.c_str(), g_a.featureCount,
             g_a.expiresAt.empty() ? "-" : g_a.expiresAt.c_str());
}

} // namespace petitauth
