// ============================================================================
//  PetitAuth.h — 卡密验证 + 云端功能位（PC 端 PetitAuth 的安卓移植 · 硬门槛版）
//
//  服务器：**地址不写进源码**（避免随代码仓库 / 交付源码外泄）
//          · 构建时注入：Android.mk 会 -include apibase.mk，里面定义 PETIT_API_BASE
//          · 设备上覆盖：<工作目录>/PetitServer.cfg 里写 base=https://...
//          · 两处都没配 -> 登录直接失败，Petit.log 里会写明原因
//          应用码 XBGD
//
//  协议（与 PC 完全一致）：
//    POST /api/pc/login                {card, hwid, version, app}      -> token / 到期 / 公告
//    POST /api/pc/anticheat/challenge  {card, hwid}                    -> nonce（2 分钟 TTL）
//    POST /api/pc/anticheat/entitle    {card, hwid, nonce, version}    -> ent + sig + kid
//    POST /api/pc/anticheat/attest     {card, hwid, trusted, detail}   -> 篡改上报（累计 3 次吊销）
//
//  信任模型（防破解 / 防重放）：
//    1) 客户端只内嵌 ES256 公钥，没有私钥 —— 改包/假面板/hosts 劫持都造不出有效签名；
//    2) ent 必须按**原始字节**验签（不能重新序列化）；
//    3) ent 必须绑定本机 hwid + 本张卡 + 本次 nonce，抄别人的/抄自己的旧响应都不认；
//    4) nonce 一次性：服务器侧用后作废（409），客户端侧再挡一遍重复 nonce；
//    5) ent 带 iat 时做回滚保护：比上次更旧的授权直接拒绝；
//    6) 功能位只在内存里、只来自签名过的 ent；本地文件改什么都不影响判定；
//    7) 授权硬 TTL：超过 20 分钟没成功续期就自动掉线（防止「拔网线冻结旧授权」）；
//    8) 验签失败 = 篡改 → 本地立即吊销 + 调 /attest 上报。
//
//  使用门槛（写死）：
//    · 面板每个功能页 / 脚本执行 / 时间加速 / 过检测 都必须先过 Gate("xb.xxx")；
//    · 未登录或功能位没下发 → 一律 fail-closed，客户端没有任何"本地解锁"入口。
// ============================================================================
#pragma once

namespace petitauth {

// 0=空闲 1=登录中 2=已授权 3=失败 4=到期 5=被吊销
enum State {
    AUTH_IDLE = 0,
    AUTH_WORKING = 1,
    AUTH_OK = 2,
    AUTH_FAILED = 3,
    AUTH_EXPIRED = 4,
    AUTH_REVOKED = 5,
};

// 功能位名字（与服务器 features 表一致）
//   xb.time / xb.collect / xb.shake / xb.fish / xb.seahunt /
//   xb.bugcatch / xb.char / xb.guard / xb.beach / xb.hotkey

// 授权硬 TTL：超过这个时间没成功续期，功能位立即失效（防「断网冻结旧授权」）
constexpr long long kEntHardTtlMs = 20LL * 60LL * 1000LL;

void Install();                 // 起验证线程（幂等）
void Tick();                    // 手动催一次（面板刷新用）

int  State();
bool Busy();
bool IsOk();                    // 已授权 && 未吊销 && 授权新鲜
const char *Message();
const char *Card();
const char *ExpiresAt();
const char *KmType();
const char *Notice();           // 服务器公告（login 的 noticeText）
const char *Hwid();

void SetCard(const char *card);  // 面板输入框改卡密
void RequestLogin();             // 面板点「登录」
void Relogin();                  // 面板点「重新登录」
void Logout();                   // 面板点「退出」

// ---- 写死的功能门槛 ----
// Gate(name) = IsOk() && features 里有 name。未授权永远 false（fail-closed）。
bool Gate(const char *name);
bool AnyFeature();
int  FeatureCount();
const char *Feature(int i);

// 安全自检（面板/看门狗调用）：授权过期、硬 TTL 到期、被吊销时清功能位
void Watchdog();

void StatusLine(char *out, unsigned cap);

} // namespace petitauth
