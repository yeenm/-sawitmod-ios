// ============================================================================
//  PetitPanel.cpp — 星布谷地 安卓全功能面板（PC 端 PetitPanel 的移植）
//
//  文件 IPC 与 PC 端**完全同名同键**，所以 PC 的 Lua 脚本不用改一行就能读懂：
//
//    面板 → 采集/赶海脚本 : PetitCmd.txt      (enabled/teleport/pickup/item_*/catch_*/
//                                             gh_*/tp_interval/once/dump/reset)
//    面板 → 钓鱼脚本      : PetitFishCmd.txt  (enabled/autocast/autopull/instant/teleport/
//                                             range/cooldown/keyword/once/dump/reset)
//    面板 → 捕虫脚本      : PetitBugCmd.txt   (enabled/autonet/netid/teleport/direct/patrol/
//                                             keyword/range/cooldown/once/dump/reset)
//    面板 → 人物脚本      : PetitCharCmd.txt  (enabled/up/down/horiz/boost/fly/noclip/
//                                             zerog/tp/tpx..z/record/gotorec/undo/drop/reset)
//    面板 → 人物脚本      : PetitCharKeys.txt (keys=space,ctrl,shift,w,a,s,d,)
//    面板 → Lua 引擎      : PetitLua.cfg      (tick/scripts/enabled)
//    面板 → 过检测        : PetitGuardCmd.txt (enabled/hide_modules/report_block/…)
//    脚本 → 面板          : Petit*Status.txt / PetitTargets.txt
//
//  与 PC 不同的只有「时间/卡密/过检测/脚本引擎」这四块：PC 是跨 DLL 取函数指针，
//  安卓这边全部在同一个 so 里，直接调 API，省掉一层 IPC。
// ============================================================================
#include "PetitPanel.h"

#include "PetitAuth.h"
#include "PanelUI.h"
#include "PetitCommon.h"
#include "PetitGuard.h"
#include "LuaHost.h"
#include "PetitSafeMode.h"
#include "TimeAccel.h"

#include "imgui/imgui.h"

#include <pthread.h>
#include <unistd.h>
#include <sys/sysctl.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

namespace petitpanel {
namespace {

// ============================================================================
//  状态（与 PC 同名）
// ============================================================================
struct PanelState {
    // ---- 采集 / 赶海（PetitCmd.txt） ----
    bool collectEnabled = false;
    bool collectTeleport = true;
    bool collectPickup = true;
    bool itemGrass = true, itemDaisy = true, itemPlum = true, itemShake = true;
    bool itemMush = true, itemShell = true, itemCoral = true;
    float tpInterval = 2.0f;

    bool catchEnabled = false;
    bool catchTp = false;
    float catchInterval = 1.2f;
    bool ghHaidan = true, ghHaiboluo = true, ghJijuxie = true, ghZhaochaoxie = true;
    bool ghQingbaizhaochao = true, ghChangmaolongxia = true, ghJinxiulongxia = true;
    bool ghHuwenduixia = true, ghShengliliming = true, ghZhengzhiaijie = true;
    bool ghPutonghuangdao = true;

    // 采集状态（PetitStatus.txt，脚本写）
    int colNearby = 0, colDone = 0, colUniscan = 0, colPicked = 0, colTries = 0, colTps = 0;
    bool colRunning = false;
    int catchNear = 0, catchCaught = 0;
    bool catchRunning = false;
    std::string colMsg;
    // PC v15 范围采集的实时状态（PetitStatus.txt 里新加的）
    int rmCollected = 0, rmFail = 0, rmOutOfRange = 0;
    std::string rmLast, rmLastNm;

    // ---- 钓鱼（PetitFishCmd.txt） ----
    bool fishEnabled = false, fishAutocast = true, fishAutopull = true;
    bool fishDirect = false, fishTeleport = false;
    int fishRange = 18, fishCooldown = 1200;
    // PC 2026-12 版脚本新增的可调参数（写进 PetitFishCmd.txt）
    int fishBiteMs = 260, fishCastHoldMs = 420, fishPullHoldMs = 320;
    int fishQteMs = 180, fishSettleMs = 500, fishScanEvery = 2, fishMaxFish = 0;
    bool fishPinFace = true, fishWalkFace = true, fishAirStand = true, fishTakeout = false;
    bool fishTpToShore = false;
    int fishTpMode = 0;

    // ---- 自动吃食物（PetitEatCmd.txt，PC「时间」页 eat_ui 的安卓版）----
    bool eatEnabled = false, eatAuto = true;
    int eatThreshold = 60;      // 体力低于该百分比就吃（脚本 threshold= 语义）
    int eatFood = 0;            // auto=0 时用这个 cfgId
    int eatCount = 1, eatCooldown = 2500;
    int eatCur = -1, eatMax = -1, eatPct = -1;
    int eatEaten = 0, eatTries = 0, eatFails = 0;
    std::string eatGate, eatRule, eatFoodList, eatMsg;

    // ---- 对话/过场跳过（PetitSkipCmd.txt，PC v1.0 脚本契约）----
    bool skipEnabled = false, skipCutscene = true, skipRequireSpeaker = true;
    bool skipChoice = false, skipOnlyFocused = true;
    int skipChoicePick = 1;
    int skipMode = 0;                 // 0=next 逐页推进  1=finish 整段结束
    int skipAdvanceMs = 120, skipFinishMs = 260, skipTickMs = 100;
    float skipCutsceneSpeed = 4.0f;
    int skipAdvanced = 0, skipFinished = 0;
    bool skipRunning = false;

    // ---- 陌生人聊天旁路（PetitChatCmd.txt，PetitChatWatch.lua）----
    bool cwEnabled = false, cwOnlyStranger = true, cwDeep = false, cwHook = false;
    int cwKeep = 300, cwTotal = 0, cwStranger = 0;
    bool cwRunning = false;
    std::string cwLog;      // PetitChatLog.txt 的尾部（面板显示用）
    std::string perfText;   // PetitPerf.txt 内容（面板「性能」区显示）
    char fishKeyword[128] = "fish,鱼,fishfakeobj";
    int fishNearby = 0, fishTargets = 0, fishCaught = 0, fishAttempts = 0;
    int fishCastOk = 0, fishCastFail = 0, fishRodOk = 0, fishInstantOk = 0;
    bool fishRunning = false;
    std::string fishPhase, fishLast;

    // 采集：PC 2026-12 版「范围采集」参数（写进 PetitCmd.txt）
    bool itemFlower = true, itemCrop = true, itemPickupNew = true, itemAreapick = false;
    bool itemGrass2 = true;   // 范围采集里的「草」（脚本 grass= 键，与采集项目的 item_grass 分开）
    bool collectRadiusMode = false, tpMulti = false;
    float collectRadius = 3.0f, collectAnimSpeed = 1.0f;
    int collectAnimHoldMs = 200, collectTickMs = 60;
    int tpDelayMs = 150, tpGapMs = 80, tpTries = 3;

    // ---- 捕虫（PetitBugCmd.txt） ----
    bool bugEnabled = false, bugAutonet = true, bugTeleport = false;
    bool bugDirect = false, bugPatrol = false, bugUseNetId = true;
    int bugRange = 12, bugCooldown = 1500, bugNetId = 20005;
    int bugTpMode = 0;
    char bugKeyword[128] = "insect,bug,net,catch,creature";
    int bugNearby = 0, bugBugs = 0, bugCaught = 0, bugAttempts = 0, bugToolId = 0;
    bool bugRunning = false;
    std::string bugPhase, bugLast;

    // ---- 人物（PetitCharCmd.txt） ----
    bool charEnabled = false, charNoclip = true, charZeroG = true, charFlyH = true;
    int charUp = 12, charDown = 8, charHoriz = 16;
    float charBoost = 3.0f;
    int charTpMode = 0;      // 0=自动 1=仅落点 2=运动学（PC v6.11 契约）
    float charTpX = 0, charTpY = 0, charTpZ = 0;
    bool charFlying = false;
    int charTpCount = 0, charTpOk = 0, charTpFail = 0, charErr = 0;
    std::string charMode, charPos, charRec, charUndo, charMsg;

    // ---- 通用 ----
    int selTab = 0;
    bool advanced = false;
    int luaPreset = 0;        // 当前脚本 tick 预设（0默认 1省电 2全开，持久化在 PetitLua.cfg 的 preset=）
    bool guardEnabled = true;

    // 目标列表（脚本遍历结果，最多 64 条）
    static const int kMaxTargets = 64;
    std::string targets[kMaxTargets];
    int targetCount = 0;
    std::string fishTargetList[kMaxTargets];
    int fishTargetCount = 0;
    std::string bugTargets[kMaxTargets];
    int bugTargetCount = 0;
};

// 静态初始化顺序坑（真机已踩）：
//   zygisk / 内置版都是在 so 的 constructor 里起线程调 panelui::Install()，
//   而 PanelState 含 std::string，属于「动态初始化」，可能在 constructor 之后才跑。
//   结果 Install() 读到的是 BSS 全 0 的 g_s —— 默认值全丢（落盘 radius=0.00 就是这么来的）。
//   改成函数内 static：首次使用时初始化，天然线程安全、顺序确定。
PanelState &PanelStateRef() {
    static PanelState s;
    return s;
}
#define g_s PanelStateRef()
std::mutex g_mtx;                 // 保护 g_s 与文件写
// 默认「收起」：只让右上角小按钮吃触摸。
// 线上事故：默认展开时，只要 ImGui 因为任何原因没画出第一帧，g_winW/g_winH 就一直是 0，
// WantsTouch 走「保守吞掉」分支把全屏触摸全吃了 —— 玩家进游戏一根手指都点不动，
// 屏幕上一个面板也没有（没 UI + 没触摸）。默认收起能让这种状态下游戏照常玩。
std::atomic<bool> g_visible{false};
// 面板窗口在 ImGui 画布里的矩形（每帧更新）：触摸命中判定用
std::atomic<float> g_winX{0}, g_winY{0}, g_winW{0}, g_winH{0};
// 收起后「菜单」小按钮的矩形
std::atomic<float> g_fabX0{0}, g_fabY0{0}, g_fabX1{0}, g_fabY1{0};
std::atomic<bool> g_installed{false};
std::atomic<long long> g_lastSync{0};

// ---- ImGui 面板存活探针（触摸门禁用）----
// draw_window() 每真正跑完一帧就刷新一次。0 = 一帧都没画出来过，
// 说明 Vulkan 通道压根没接管上（本机游戏走 GLES / 指针没收养到 / 初始化失败）。
std::atomic<long long> g_lastDrawMs{0};
std::atomic<long long> g_drawFrames{0};

// 虚拟方向键（人物页）
std::atomic<bool> kSpace{false}, kCtrl{false}, kShift{false};
std::atomic<bool> kW{false}, kA{false}, kS{false}, kD{false};
bool g_lastKeysWritten = false;
char g_lastKeysLine[96] = "";

// ============================================================================
//  文件 IO 小工具
// ============================================================================
long long mono_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long) ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

bool kv_int(const char *file, const char *key, int &out) {
    char buf[128];
    if (!petit::ReadKV(file, key, buf, sizeof(buf))) return false;
    out = (int) strtol(buf, nullptr, 10);
    return true;
}

bool kv_bool(const char *file, const char *key, bool &out) {
    int v = 0;
    if (!kv_int(file, key, v)) return false;
    out = v != 0;
    return true;
}

bool kv_float(const char *file, const char *key, float &out) {
    char buf[128];
    if (!petit::ReadKV(file, key, buf, sizeof(buf))) return false;
    out = (float) strtod(buf, nullptr);
    return true;
}

bool kv_str(const char *file, const char *key, std::string &out) {
    char buf[512];
    if (!petit::ReadKV(file, key, buf, sizeof(buf))) return false;
    out = buf;
    return true;
}

// ============================================================================
//  命令文件写入（与 PC 的 collect_save_cmd 等一一对应）
// ============================================================================
void write_collect_cmd(bool once = false, bool dump = false, bool reset = false) {
    FILE *f = petit::OpenWrite("PetitCmd.txt");
    if (!f) return;
    fprintf(f, "enabled=%d\n", g_s.collectEnabled ? 1 : 0);
    fprintf(f, "teleport=%d\n", g_s.collectTeleport ? 1 : 0);
    fprintf(f, "pickup=%d\n", g_s.collectPickup ? 1 : 0);
    fprintf(f, "item_grass=%d\n", g_s.itemGrass ? 1 : 0);
    fprintf(f, "item_daisy=%d\n", g_s.itemDaisy ? 1 : 0);
    fprintf(f, "item_plum=%d\n", g_s.itemPlum ? 1 : 0);
    fprintf(f, "item_shake=%d\n", g_s.itemShake ? 1 : 0);
    fprintf(f, "item_mush=%d\n", g_s.itemMush ? 1 : 0);
    fprintf(f, "item_shell=%d\n", g_s.itemShell ? 1 : 0);
    fprintf(f, "item_coral=%d\n", g_s.itemCoral ? 1 : 0);
    fprintf(f, "catch_enable=%d\n", g_s.catchEnabled ? 1 : 0);
    fprintf(f, "catch_enabled=%d\n", g_s.catchEnabled ? 1 : 0);
    fprintf(f, "catch_tp=%d\n", g_s.catchTp ? 1 : 0);
    fprintf(f, "catch_interval=%.2f\n", g_s.catchInterval);
    fprintf(f, "gh_haidan=%d\n", g_s.ghHaidan ? 1 : 0);
    fprintf(f, "gh_haiboluo=%d\n", g_s.ghHaiboluo ? 1 : 0);
    fprintf(f, "gh_jijuxie=%d\n", g_s.ghJijuxie ? 1 : 0);
    fprintf(f, "gh_zhaochaoxie=%d\n", g_s.ghZhaochaoxie ? 1 : 0);
    fprintf(f, "gh_qingbaizhaochao=%d\n", g_s.ghQingbaizhaochao ? 1 : 0);
    fprintf(f, "gh_changmaolongxia=%d\n", g_s.ghChangmaolongxia ? 1 : 0);
    fprintf(f, "gh_jinxiulongxia=%d\n", g_s.ghJinxiulongxia ? 1 : 0);
    fprintf(f, "gh_huwenduixia=%d\n", g_s.ghHuwenduixia ? 1 : 0);
    fprintf(f, "gh_shengliliming=%d\n", g_s.ghShengliliming ? 1 : 0);
    fprintf(f, "gh_zhengzhiaijie=%d\n", g_s.ghZhengzhiaijie ? 1 : 0);
    fprintf(f, "gh_putonghuangdao=%d\n", g_s.ghPutonghuangdao ? 1 : 0);
    fprintf(f, "tp_interval=%.2f\n", g_s.tpInterval);
    // ---- PC v15 脚本契约（缺了这些键，脚本会用内置默认值，面板就「点了没反应」）----
    fprintf(f, "flower=%d\n", g_s.itemFlower ? 1 : 0);
    fprintf(f, "grass=%d\n", g_s.itemGrass2 ? 1 : 0);
    fprintf(f, "crop=%d\n", g_s.itemCrop ? 1 : 0);
    fprintf(f, "pickup=%d\n", g_s.itemPickupNew ? 1 : 0);
    fprintf(f, "areapick=%d\n", g_s.itemAreapick ? 1 : 0);
    fprintf(f, "item_flower=%d\n", g_s.itemFlower ? 1 : 0);
    fprintf(f, "item_crop=%d\n", g_s.itemCrop ? 1 : 0);
    fprintf(f, "item_pickup=%d\n", g_s.itemPickupNew ? 1 : 0);
    fprintf(f, "item_areapick=%d\n", g_s.itemAreapick ? 1 : 0);
    // 钳制：状态文件里可能读回 0（旧配置），不能把 0 传给脚本
    const float rmR   = g_s.collectRadius   < 0.5f ? 3.0f  : g_s.collectRadius;
    const float rmA   = g_s.collectAnimSpeed < 1.0f ? 1.0f : g_s.collectAnimSpeed;
    const int   rmHold = g_s.collectAnimHoldMs < 50  ? 200  : g_s.collectAnimHoldMs;
    const int   rmTick = g_s.collectTickMs     < 20  ? 60   : g_s.collectTickMs;
    const int   tpD    = g_s.tpDelayMs         < 50  ? 150  : g_s.tpDelayMs;
    const int   tpG    = g_s.tpGapMs           < 10  ? 80   : g_s.tpGapMs;
    const int   tpT    = g_s.tpTries           < 1   ? 3    : g_s.tpTries;
    fprintf(f, "radius_mode=%d\n", g_s.collectRadiusMode ? 1 : 0);
    fprintf(f, "radius=%.2f\n", (double) rmR);
    fprintf(f, "anim_speed=%.2f\n", (double) rmA);
    fprintf(f, "anim_hold_ms=%d\n", rmHold);
    fprintf(f, "tick_ms=%d\n", rmTick);
    fprintf(f, "tp_delay_ms=%d\n", tpD);
    fprintf(f, "tp_gap_ms=%d\n", tpG);
    fprintf(f, "tp_multi=%d\n", g_s.tpMulti ? 1 : 0);
    fprintf(f, "tp_tries=%d\n", tpT);
    if (once) fprintf(f, "once=1\n");
    if (dump) fprintf(f, "dump=1\n");
    if (reset) fprintf(f, "reset=1\n");
    fclose(f);
    petit::CommitWrite("PetitCmd.txt");
}

void write_bug_cmd(bool once = false, bool dump = false, bool reset = false) {
    FILE *f = petit::OpenWrite("PetitBugCmd.txt");
    if (!f) return;
    fprintf(f, "enabled=%d\n", g_s.bugEnabled ? 1 : 0);
    fprintf(f, "autonet=%d\n", g_s.bugAutonet ? 1 : 0);
    fprintf(f, "netid=%d\n", g_s.bugNetId);
    fprintf(f, "teleport=%d\n", g_s.bugTeleport ? 1 : 0);
    fprintf(f, "direct=%d\n", g_s.bugDirect ? 1 : 0);
    fprintf(f, "patrol=%d\n", g_s.bugPatrol ? 1 : 0);
    fprintf(f, "keyword=%s\n", g_s.bugKeyword);
    fprintf(f, "range=%d\n", g_s.bugRange);
    fprintf(f, "cooldown=%d\n", g_s.bugCooldown);
    fprintf(f, "tpmode=%d\n", g_s.bugTpMode < 0 || g_s.bugTpMode > 2 ? 0 : g_s.bugTpMode);
    if (once) fprintf(f, "once=1\n");
    if (dump) fprintf(f, "dump=1\n");
    if (reset) fprintf(f, "reset=1\n");
    fclose(f);
    petit::CommitWrite("PetitBugCmd.txt");
}

void write_fish_cmd(bool once = false, bool dump = false, bool reset = false,
                    bool instant = false, bool takeoutOnce = false, bool probeOnce = false,
                    bool diagOnce = false) {
    FILE *f = petit::OpenWrite("PetitFishCmd.txt");
    if (!f) return;
    fprintf(f, "enabled=%d\n", g_s.fishEnabled ? 1 : 0);
    fprintf(f, "autocast=%d\n", g_s.fishAutocast ? 1 : 0);
    fprintf(f, "autopull=%d\n", g_s.fishAutopull ? 1 : 0);
    fprintf(f, "instant=%d\n", g_s.fishDirect ? 1 : 0);
    fprintf(f, "teleport=%d\n", g_s.fishTeleport ? 1 : 0);
    fprintf(f, "range=%d\n", g_s.fishRange);
    fprintf(f, "cooldown=%d\n", g_s.fishCooldown);
    fprintf(f, "keyword=%s\n", g_s.fishKeyword);
    // ---- PC 2026-12 版钓鱼脚本契约（40 个键里影响行为的那些）----
    const int fBite = g_s.fishBiteMs     < 80  ? 260 : g_s.fishBiteMs;
    const int fCast = g_s.fishCastHoldMs < 100 ? 420 : g_s.fishCastHoldMs;
    const int fPull = g_s.fishPullHoldMs < 100 ? 320 : g_s.fishPullHoldMs;
    const int fQte  = g_s.fishQteMs      < 60  ? 180 : g_s.fishQteMs;
    const int fSet  = g_s.fishSettleMs   < 100 ? 500 : g_s.fishSettleMs;
    const int fScan = g_s.fishScanEvery  < 1   ? 2   : g_s.fishScanEvery;
    const int fMax  = g_s.fishMaxFish    < 0   ? 0   : g_s.fishMaxFish;
    fprintf(f, "bite_ms=%d\n", fBite);
    fprintf(f, "cast_hold_ms=%d\n", fCast);
    fprintf(f, "pull_hold_ms=%d\n", fPull);
    fprintf(f, "qte_ms=%d\n", fQte);
    fprintf(f, "settle_ms=%d\n", fSet);
    fprintf(f, "scan_every=%d\n", fScan);
    fprintf(f, "max_fish=%d\n", fMax);
    fprintf(f, "pinface=%d\n", g_s.fishPinFace ? 1 : 0);
    fprintf(f, "walkface=%d\n", g_s.fishWalkFace ? 1 : 0);
    fprintf(f, "airstand=0\n");   // 空中站立分支在脚本里引用了后定义函数，安卓端禁用
    fprintf(f, "takeout=%d\n", g_s.fishTakeout ? 1 : 0);
    fprintf(f, "tp_to_shore=%d\n", g_s.fishTpToShore ? 1 : 0);
    fprintf(f, "tpmode=%d\n", g_s.fishTpMode < 0 || g_s.fishTpMode > 2 ? 0 : g_s.fishTpMode);
    if (once) fprintf(f, "once=1\n");
    if (dump) fprintf(f, "dump=1\n");
    if (takeoutOnce) fprintf(f, "takeout=1\n");
    if (probeOnce) fprintf(f, "probe=1\n");
    if (diagOnce) fprintf(f, "dump=1\n");   // 脚本只认 dump=1
    if (reset) fprintf(f, "reset=1\n");
    if (instant) fprintf(f, "instant_once=1\n");
    fclose(f);
    petit::CommitWrite("PetitFishCmd.txt");
}

// 陌生人聊天旁路（PetitChatWatch.lua）：契约 keys = enabled / only_stranger / keep / clear / deep
void write_chatwatch_cmd(bool clear = false) {
    FILE *f = petit::OpenWrite("PetitChatCmd.txt");
    if (!f) return;
    fprintf(f, "enabled=%d\n", g_s.cwEnabled ? 1 : 0);
    fprintf(f, "only_stranger=%d\n", g_s.cwOnlyStranger ? 1 : 0);
    fprintf(f, "keep=%d\n", g_s.cwKeep < 20 ? 300 : g_s.cwKeep);
    fprintf(f, "deep=%d\n", g_s.cwDeep ? 1 : 0);
    if (clear) fprintf(f, "clear=1\n");
    fclose(f);
    petit::CommitWrite("PetitChatCmd.txt");
}

void write_skip_cmd() {
    FILE *f = petit::OpenWrite("PetitSkipCmd.txt");
    if (!f) return;
    fprintf(f, "enabled=%d\n", g_s.skipEnabled ? 1 : 0);
    fprintf(f, "mode=%s\n", g_s.skipMode == 1 ? "finish" : "next");
    fprintf(f, "advance_ms=%d\n", g_s.skipAdvanceMs < 60 ? 120 : g_s.skipAdvanceMs);
    fprintf(f, "finish_ms=%d\n", g_s.skipFinishMs < 100 ? 260 : g_s.skipFinishMs);
    fprintf(f, "cutscene=%d\n", g_s.skipCutscene ? 1 : 0);
    fprintf(f, "cutscene_speed=%.1f\n", (double) (g_s.skipCutsceneSpeed < 1.0f ? 4.0f : g_s.skipCutsceneSpeed));
    fprintf(f, "require_speaker=%d\n", g_s.skipRequireSpeaker ? 1 : 0);
    fprintf(f, "tick_ms=%d\n", g_s.skipTickMs < 50 ? 100 : g_s.skipTickMs);
    fprintf(f, "choice=%d\n", g_s.skipChoice ? 1 : 0);
    fprintf(f, "choice_pick=%d\n", g_s.skipChoicePick < 1 ? 1 : g_s.skipChoicePick);
    fprintf(f, "choice_ms=900\n");
    fprintf(f, "only_focused=%d\n", g_s.skipOnlyFocused ? 1 : 0);
    fprintf(f, "max_advance=400\n");
    fclose(f);
    petit::CommitWrite("PetitSkipCmd.txt");
}

// 自动吃食物（PetitEatCmd.txt）：契约 = enabled/auto/food/threshold/count/cooldown/force/probe
// PC 的 low/full 是「点数」；脚本 v5 只认 threshold（百分比），所以面板统一用百分比，
// 语义等价（低于 N% 吃、吃完体力到上限自动停）。
void write_eat_cmd(bool probe = false, bool forceOnce = false) {
    FILE *f = petit::OpenWrite("PetitEatCmd.txt");
    if (!f) return;
    fprintf(f, "enabled=%d\n", g_s.eatEnabled ? 1 : 0);
    fprintf(f, "auto=%d\n", g_s.eatAuto ? 1 : 0);
    fprintf(f, "food=%d\n", g_s.eatFood < 0 ? 0 : g_s.eatFood);
    fprintf(f, "threshold=%d\n", g_s.eatThreshold < 1 ? 1 : (g_s.eatThreshold > 99 ? 99 : g_s.eatThreshold));
    fprintf(f, "count=%d\n", g_s.eatCount < 1 ? 1 : g_s.eatCount);
    fprintf(f, "cooldown=%d\n", g_s.eatCooldown < 500 ? 2500 : g_s.eatCooldown);
    fprintf(f, "dry=0\n");
    if (probe) fprintf(f, "probe=1\n");
    if (forceOnce) fprintf(f, "force=1\n");
    fclose(f);
    petit::CommitWrite("PetitEatCmd.txt");
    petit::Log("[Panel] 写入 PetitEatCmd（enabled=%d auto=%d th=%d probe=%d force=%d）",
               g_s.eatEnabled ? 1 : 0, g_s.eatAuto ? 1 : 0, g_s.eatThreshold, probe, forceOnce);
}

// PetitEatStatus.txt 是**单行空格分隔**的 k=v（和别的状态文件不同），单独解析
int eat_kv(const char *line, const char *key, char *out, size_t cap) {
    const size_t kl = strlen(key);
    const char *p = line;
    while (p && *p) {
        const char *sp = strchr(p, ' ');
        const char *end = sp ? sp : p + strlen(p);
        if ((size_t) (end - p) > kl && strncmp(p, key, kl) == 0 && p[kl] == '=') {
            size_t n = (size_t) (end - p - kl - 1);
            if (n >= cap) n = cap - 1;
            memcpy(out, p + kl + 1, n);
            out[n] = 0;
            return 1;
        }
        if (!sp) break;
        p = sp + 1;
    }
    return 0;
}

void load_eat_status() {
    FILE *fp = petit::Fopen("PetitEatStatus.txt", "rb");
    if (!fp) return;
    char line[1200];
    const size_t n = fread(line, 1, sizeof(line) - 1, fp);
    fclose(fp);
    line[n] = 0;
    char v[256];
    if (eat_kv(line, "stamina", v, sizeof(v))) g_s.eatCur = atoi(v);
    if (eat_kv(line, "max", v, sizeof(v))) g_s.eatMax = atoi(v);
    if (eat_kv(line, "pct", v, sizeof(v))) g_s.eatPct = atoi(v);
    if (eat_kv(line, "gate", v, sizeof(v))) g_s.eatGate = v;
    if (eat_kv(line, "rule", v, sizeof(v))) g_s.eatRule = v;
    if (eat_kv(line, "eaten", v, sizeof(v))) g_s.eatEaten = atoi(v);
    if (eat_kv(line, "tries", v, sizeof(v))) g_s.eatTries = atoi(v);
    if (eat_kv(line, "fails", v, sizeof(v))) g_s.eatFails = atoi(v);
    if (eat_kv(line, "msg", v, sizeof(v))) g_s.eatMsg = v;
    const char *fo = strstr(line, "food=[");
    if (fo) {
        const char *e = strchr(fo + 6, ']');
        if (e) g_s.eatFoodList.assign(fo + 6, (size_t) (e - (fo + 6)));
    }
    // 首次拿到真实上限时，把阈值对齐 PC 的「满格自动停」语义
    if (g_s.eatMax > 0 && g_s.eatThreshold <= 0) g_s.eatThreshold = 60;
}

void write_char_cmd(const char *shot = nullptr) {
    FILE *f = petit::OpenWrite("PetitCharCmd.txt");
    if (!f) return;
    fprintf(f, "enabled=%d\n", g_s.charEnabled ? 1 : 0);
    fprintf(f, "up=%d\n", g_s.charUp);
    fprintf(f, "down=%d\n", g_s.charDown);
    fprintf(f, "horiz=%d\n", g_s.charHoriz);
    fprintf(f, "boost=%.2f\n", g_s.charBoost);
    fprintf(f, "fly=%d\n", g_s.charFlyH ? 1 : 0);
    fprintf(f, "noclip=%d\n", g_s.charNoclip ? 1 : 0);
    fprintf(f, "zerog=%d\n", g_s.charZeroG ? 1 : 0);
    fprintf(f, "tpmode=%d\n", g_s.charTpMode < 0 || g_s.charTpMode > 2 ? 0 : g_s.charTpMode);
    if (shot) {
        if (strcmp(shot, "tp") == 0) {
            fprintf(f, "tpx=%.2f\n", g_s.charTpX);
            fprintf(f, "tpy=%.2f\n", g_s.charTpY);
            fprintf(f, "tpz=%.2f\n", g_s.charTpZ);
            fprintf(f, "tp=1\n");
        } else if (strcmp(shot, "fly") == 0 || strcmp(shot, "stop") == 0) {
            // 这两个只改开关状态（enabled/fly 上面已经写过），不再写一次性键
        } else {
            // drop / record / gotorec / undo / reset 都是脚本的一次性指令
            fprintf(f, "%s=1\n", shot);
        }
    }
    fclose(f);
    petit::CommitWrite("PetitCharCmd.txt");
}

// 虚拟方向键 → PetitCharKeys.txt（PC 是 GetAsyncKeyState 轮询，安卓改成事件驱动）
void write_char_keys() {
    char line[96];
    snprintf(line, sizeof(line), "keys=%s%s%s%s%s%s%s\n",
             kSpace ? "space," : "", kCtrl ? "ctrl," : "", kShift ? "shift," : "",
             kW ? "w," : "", kA ? "a," : "", kS ? "s," : "", kD ? "d," : "");
    const bool any = kSpace || kCtrl || kShift || kW || kA || kS || kD;
    // 与上一次写出的内容完全一样就不落盘（面板每帧都会调这个函数）
    if (strcmp(line, g_lastKeysLine) == 0) return;
    snprintf(g_lastKeysLine, sizeof(g_lastKeysLine), "%s", line);
    g_lastKeysWritten = any;
    FILE *f = petit::OpenWrite("PetitCharKeys.txt");
    if (!f) return;
    fputs(line, f);
    fclose(f);
    petit::CommitWrite("PetitCharKeys.txt");
}

// 读 /proc/cpuinfo 的处理器个数（用于自动选档；失败返回 0）
int cpu_cores() {
    int n = 0;
    size_t len = sizeof(n);
    if (sysctlbyname("hw.ncpu", &n, &len, nullptr, 0) != 0) return 0;
    return n;
}

// 从 PetitPerf.txt 里取出 batch peak（毫秒；没有就 -1）
double perf_batch_peak_ms() {
    char buf[2048];
    FILE *fp = petit::Fopen("PetitPerf.txt", "rb");
    if (!fp) return -1.0;
    const size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = 0;
    const char *p = strstr(buf, "peak=");
    if (!p) return -1.0;
    return strtod(p + 5, nullptr);
}

// 读 PetitPerf.txt，找出峰值最大的脚本（"%s %.1fms"），没有慢脚本返回 false
bool perf_worst_script(char *out, size_t cap, double *ms) {
    char buf[4096];
    FILE *fp = petit::Fopen("PetitPerf.txt", "rb");
    if (!fp) return false;
    const size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = 0;
    double worst = 0.0;
    char name[64] = {0};
    char *save = nullptr;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(nullptr, "\n", &save)) {
        if (strchr(line, ',') == nullptr) continue;
        if (strncmp(line, "script,", 7) == 0) continue;
        char nm[64] = {0};
        double last = 0, peak = 0;
        unsigned long long runs = 0;
        // name,last_ms,peak_ms,...
        if (sscanf(line, "%63[^,],%lf,%lf", nm, &last, &peak) != 3) continue;
        (void) last;
        (void) runs;
        if (peak > worst) { worst = peak; snprintf(name, sizeof(name), "%s", nm); }
    }
    if (worst <= 0.0 || !name[0]) return false;
    if (ms) *ms = worst;
    snprintf(out, cap, "%s", name);
    return true;
}

// 脚本 tick 预设：0=默认（PC 同款） 1=省电（弱机/长时间挂机） 2=全开（高刷/强机）
void write_lua_cfg_preset(int preset) {
    const char *scripts = nullptr;
    switch (preset) {
        case 1:
            // 省电：人物 80ms、其它 200ms、聊天/跳过降频。抓取/钓鱼仍可用，只是反应慢一拍。
            scripts = "PetitLua.lua@500,PetitCollect.lua@200,PetitFish.lua@200,"
                      "PetitSeaHunt.lua@200,PetitBugAuto.lua@200,PetitChar.lua@80,"
                      "PetitEat.lua@300,PetitChatFull.lua@1000,PetitSkipTalk.lua@300,"
                      "PetitChatWatch.lua@2000";
            break;
        case 2:
            // 全开：人物 30ms、其它 60~100ms。强机专用，弱机别选（自适应降频会自己调回来）。
            scripts = "PetitLua.lua@150,PetitCollect.lua@80,PetitFish.lua@60,"
                      "PetitSeaHunt.lua@60,PetitBugAuto.lua@60,PetitChar.lua@30,"
                      "PetitEat.lua@80,PetitChatFull.lua@300,PetitSkipTalk.lua@120,"
                      "PetitChatWatch.lua@600";
            break;
        default:
            scripts = "PetitLua.lua@200,PetitCollect.lua@120,PetitFish.lua@100,"
                      "PetitSeaHunt.lua@100,PetitBugAuto.lua@100,PetitChar.lua@40,"
                      "PetitEat.lua@100,PetitChatFull.lua@500,PetitSkipTalk.lua@200,"
                      "PetitChatWatch.lua@1000";
            break;
    }
    FILE *f = petit::OpenWrite("PetitLua.cfg");
    if (!f) return;
    fprintf(f, "# PetitLua 安卓 XLua 注入通道（面板覆盖写）\n");
    fprintf(f, "preset=%d\ntick=100\nenabled=1\nscripts=%s\n", preset, scripts);
    fclose(f);
    petit::CommitWrite("PetitLua.cfg");
    petit::Log("[Panel] 脚本预设=%d 已写入", preset);
}

void write_lua_cfg() {
    FILE *f = petit::OpenWrite("PetitLua.cfg");
    if (!f) return;
    fputs("# PetitLua - 安卓 XLua 注入通道（面板会覆盖写这里）\n"
          "# tick: 默认脚本间隔(ms)；scripts: 逗号分隔，@ms 为单脚本间隔\n"
          "tick=100\n"
          "enabled=1\n"
          "scripts=PetitLua.lua@200,PetitCollect.lua@120,PetitFish.lua@100,PetitSeaHunt.lua@100,"
          "PetitBugAuto.lua@100,PetitChar.lua@40,PetitEat.lua@100,PetitChatFull.lua@500,"
          "PetitSkipTalk.lua@200,PetitChatWatch.lua@1000\n",
          f);
    fclose(f);
    petit::CommitWrite("PetitLua.cfg");
}

// ============================================================================
//  状态同步（脚本 → 面板）
// ============================================================================
void load_collect_status() {
    int v = 0;
    if (kv_int("PetitStatus.txt", "nearby", v)) g_s.colNearby = v;
    if (kv_int("PetitStatus.txt", "collected", v)) g_s.colDone = v;
    if (kv_int("PetitStatus.txt", "uniscan", v)) g_s.colUniscan = v;
    if (kv_int("PetitStatus.txt", "picked", v)) g_s.colPicked = v;
    if (kv_int("PetitStatus.txt", "tries", v)) g_s.colTries = v;
    if (kv_int("PetitStatus.txt", "tps", v)) g_s.colTps = v;
    if (kv_int("PetitStatus.txt", "catch_near", v)) g_s.catchNear = v;
    // PetitSeaHunt.lua 把赶海读数写成 seacatch_*（与 PetitCollect 共用 PetitStatus.txt）
    if (kv_int("PetitStatus.txt", "seacatch_near", v)) g_s.catchNear = v;
    if (kv_int("PetitStatus.txt", "seacatch_caught", v)) g_s.catchCaught = v;
    if (kv_int("PetitStatus.txt", "catch_caught", v)) g_s.catchCaught = v;
    if (kv_int("PetitStatus.txt", "seacatch_attempts", v)) g_s.colTries = v;
    bool seaRun = false;
    if (kv_bool("PetitStatus.txt", "seacatch_running", seaRun)) g_s.catchRunning = seaRun;
    bool b = false;
    if (kv_bool("PetitStatus.txt", "running", b)) g_s.colRunning = b;
    std::string s;
    if (kv_str("PetitStatus.txt", "msg", s)) g_s.colMsg = s;
    if (kv_int("PetitStatus.txt", "rm_collected", v)) g_s.rmCollected = v;
    if (kv_int("PetitStatus.txt", "rm_fail", v)) g_s.rmFail = v;
    if (kv_int("PetitStatus.txt", "rm_outofrange", v)) g_s.rmOutOfRange = v;
    if (kv_str("PetitStatus.txt", "rm_last", s)) g_s.rmLast = s;
    if (kv_str("PetitStatus.txt", "rm_lastnm", s)) g_s.rmLastNm = s;

    // 目标列表 name|detail
    g_s.targetCount = 0;
    FILE *f = petit::Fopen("PetitTargets.txt", "rb");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f) && g_s.targetCount < PanelState::kMaxTargets) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = 0;
            if (!line[0]) continue;
            for (char *p = line; *p; p++) if (*p == '|') *p = ' ';
            g_s.targets[g_s.targetCount++] = line;
        }
        fclose(f);
    }
}

void load_bug_status() {
    int v = 0;
    if (kv_int("PetitBugStatus.txt", "nearby", v)) g_s.bugNearby = v;
    if (kv_int("PetitBugStatus.txt", "bugs", v)) g_s.bugBugs = v;
    if (kv_int("PetitBugStatus.txt", "caught", v)) g_s.bugCaught = v;
    if (kv_int("PetitBugStatus.txt", "attempts", v)) g_s.bugAttempts = v;
    if (kv_int("PetitBugStatus.txt", "toolid", v)) g_s.bugToolId = v;
    if (kv_int("PetitBugStatus.txt", "netid", v)) g_s.bugNetId = v;
    bool b = false;
    if (kv_bool("PetitBugStatus.txt", "running", b)) g_s.bugRunning = b;
    std::string s;
    if (kv_str("PetitBugStatus.txt", "phase", s)) g_s.bugPhase = s;
    if (kv_str("PetitBugStatus.txt", "last", s)) g_s.bugLast = s;

    g_s.bugTargetCount = 0;
    FILE *f = petit::Fopen("PetitBugTargets.txt", "rb");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f) && g_s.bugTargetCount < PanelState::kMaxTargets) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = 0;
            if (!line[0]) continue;
            for (char *p = line; *p; p++) if (*p == '|') *p = ' ';
            g_s.bugTargets[g_s.bugTargetCount++] = line;
        }
        fclose(f);
    }
}

void load_fish_status() {
    int v = 0;
    if (kv_int("PetitFishStatus.txt", "nearby", v)) g_s.fishNearby = v;
    if (kv_int("PetitFishStatus.txt", "fish", v)) g_s.fishTargets = v;
    if (kv_int("PetitFishStatus.txt", "caught", v)) g_s.fishCaught = v;
    if (kv_int("PetitFishStatus.txt", "attempts", v)) g_s.fishAttempts = v;
    if (kv_int("PetitFishStatus.txt", "castok", v)) g_s.fishCastOk = v;
    if (kv_int("PetitFishStatus.txt", "castfail", v)) g_s.fishCastFail = v;
    if (kv_int("PetitFishStatus.txt", "instantok", v)) g_s.fishInstantOk = v;
    if (kv_int("PetitFishStatus.txt", "rod", v)) g_s.fishRodOk = v;
    bool b = false;
    if (kv_bool("PetitFishStatus.txt", "running", b)) g_s.fishRunning = b;
    std::string s;
    if (kv_str("PetitFishStatus.txt", "phase", s)) g_s.fishPhase = s;
    if (kv_str("PetitFishStatus.txt", "last", s)) g_s.fishLast = s;

    g_s.fishTargetCount = 0;
    FILE *f = petit::Fopen("PetitFishTargets.txt", "rb");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f) && g_s.fishTargetCount < PanelState::kMaxTargets) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = 0;
            if (!line[0]) continue;
            for (char *p = line; *p; p++) if (*p == '|') *p = ' ';
            g_s.fishTargetList[g_s.fishTargetCount++] = line;
        }
        fclose(f);
    }
}

void load_char_status() {
    int v = 0;
    if (kv_int("PetitCharStatus.txt", "tpcount", v)) g_s.charTpCount = v;
    if (kv_int("PetitCharStatus.txt", "tpok", v)) g_s.charTpOk = v;
    if (kv_int("PetitCharStatus.txt", "tpfail", v)) g_s.charTpFail = v;
    if (kv_int("PetitCharStatus.txt", "err", v)) g_s.charErr = v;
    bool b = false;
    if (kv_bool("PetitCharStatus.txt", "flying", b)) g_s.charFlying = b;
    std::string s;
    if (kv_str("PetitCharStatus.txt", "mode", s)) g_s.charMode = s;
    if (kv_str("PetitCharStatus.txt", "pos", s)) {
        g_s.charPos = s;
        float x, y, z;
        if (sscanf(s.c_str(), "%f,%f,%f", &x, &y, &z) == 3) {
            if (g_s.charTpX == 0 && g_s.charTpY == 0 && g_s.charTpZ == 0) {
                g_s.charTpX = x;
                g_s.charTpY = y;
                g_s.charTpZ = z;
            }
        }
    }
    if (kv_str("PetitCharStatus.txt", "rec", s)) g_s.charRec = s;
    if (kv_str("PetitCharStatus.txt", "undo", s)) g_s.charUndo = s;
    if (kv_str("PetitCharStatus.txt", "msg", s)) g_s.charMsg = s;
}

// 性能探针（LuaHost 每 18 秒写一次 PetitPerf.txt）
void load_perf_probe() {
    FILE *fp = petit::Fopen("PetitPerf.txt", "rb");
    if (!fp) return;
    char buf[2048];
    const size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = 0;
    g_s.perfText.assign(buf, n);
}

// 陌生人聊天：状态 + 日志尾部（面板显示）
void load_chatwatch_status() {
    int v = 0;
    if (kv_int("PetitChatStatus.txt", "total", v)) g_s.cwTotal = v;
    if (kv_int("PetitChatStatus.txt", "stranger", v)) g_s.cwStranger = v;
    bool b = false;
    if (kv_bool("PetitChatStatus.txt", "running", b)) g_s.cwRunning = b;
    // 只取尾部 ~6KB，避免读整个日志拖慢同步线程
    FILE *fp = petit::Fopen("PetitChatLog.txt", "rb");
    if (!fp) return;
    fseek(fp, 0, SEEK_END);
    const long len = ftell(fp);
    const long want = 6144;
    long start = len > want ? len - want : 0;
    fseek(fp, start, SEEK_SET);
    std::string buf;
    buf.resize((size_t) (len - start));
    const size_t rd = fread(&buf[0], 1, buf.size(), fp);
    fclose(fp);
    buf.resize(rd);
    g_s.cwLog = buf;
}

void *sync_worker(void *) {
    petit_name_thread("petit-sync");
    petit::Log("[Panel] 状态同步线程启动");
    int iter = 0;
    for (;;) {
        usleep(250 * 1000);
        // 启动前 5 秒每轮都自检工作目录：zygisk 注入发生在 Application 之前，
        // 首次解析常常只能落到不可写目录，进程起来后要尽快纠正过来，
        // 否则面板/脚本的配置文件会全部写进“黑洞”。
        if (iter < 20) {
            iter++;
            petit::SelfTest("boot");
            std::lock_guard<std::mutex> lk(g_mtx);
            if (!petit::FileExists("PetitCmd.txt")) write_collect_cmd();
            if (!petit::FileExists("PetitBugCmd.txt")) write_bug_cmd();
            if (!petit::FileExists("PetitFishCmd.txt")) write_fish_cmd();
            if (!petit::FileExists("PetitCharCmd.txt")) write_char_cmd();
            {
        // 预设：有 preset= 就用用户的；第一次（老配置/新装）按设备自动选一次再落盘。
        // 判据：上次 batch peak（>12ms 说明扛不住 -> 省电）+ CPU 核数（<=4 核 -> 省电）。
        char pbuf[16] = {0};
        if (petit::ReadKV("PetitLua.cfg", "preset", pbuf, sizeof(pbuf))) {
            const int p = atoi(pbuf);
            g_s.luaPreset = (p >= 0 && p <= 2) ? p : 0;
        } else {
            const int cores = cpu_cores();
            const double peak = perf_batch_peak_ms();
            int pick = 0;
            if (peak >= 12.0) pick = 1;
            else if (cores > 0 && cores <= 4) pick = 1;
            else if (peak >= 0.0 && peak <= 4.0 && cores >= 8) pick = 0;   // 保持默认档
            g_s.luaPreset = pick;
            write_lua_cfg_preset(pick);
            petit::Log("[Panel] 首次自动选档 -> 预设=%d（cores=%d peak=%.1fms）", pick, cores, peak);
        }
    }

    // ---- 配置契约自愈（v2.1.1）----
    // 老版本面板写的 PetitCmd.txt / PetitFishCmd.txt 里没有 PC v15 / v6.11 脚本
    // 需要的键（radius_mode / anim_speed / item_flower / bite_ms …）。脚本读不到
    // 就用内置默认值，表现就是「面板上点了、游戏里没反应」。这里检测标记键，
    // 缺了就把四份 cmд 按新契约重写一次（用户自己改过的值会读回来再写，不会丢）。
    {
        char probe[64] = {0};
        const bool needCollect = !petit::ReadKV("PetitCmd.txt", "radius_mode", probe, sizeof(probe));
        const bool needFish    = !petit::ReadKV("PetitFishCmd.txt", "bite_ms", probe, sizeof(probe));
        const bool needEat     = !petit::ReadKV("PetitEatCmd.txt", "cooldown", probe, sizeof(probe));
        const bool needChar    = !petit::ReadKV("PetitCharCmd.txt", "zerog", probe, sizeof(probe));
        const bool needSkip    = !petit::ReadKV("PetitSkipCmd.txt", "cutscene_speed", probe, sizeof(probe));
        const bool needChatW   = !petit::ReadKV("PetitChatCmd.txt", "only_stranger", probe, sizeof(probe));
        if (needCollect) {
            load_collect_status();
            // 新契约字段的出厂默认（必须显式赋，否则可能带着 0 写出去）
            g_s.itemFlower = true;  g_s.itemCrop = true;
            g_s.itemPickupNew = true; g_s.itemAreapick = false;
            g_s.collectRadiusMode = false; g_s.collectRadius = 3.0f;
            g_s.collectAnimSpeed = 1.0f; g_s.collectAnimHoldMs = 200;
            g_s.collectTickMs = 60; g_s.tpDelayMs = 150; g_s.tpGapMs = 80;
            g_s.tpMulti = false; g_s.tpTries = 3;
            write_collect_cmd();
        }
        if (needFish) {
            load_fish_status();
            g_s.fishBiteMs = 260; g_s.fishCastHoldMs = 420; g_s.fishPullHoldMs = 320;
            g_s.fishQteMs = 180; g_s.fishSettleMs = 500; g_s.fishScanEvery = 2;
            g_s.fishMaxFish = 0;
            g_s.fishPinFace = true; g_s.fishWalkFace = true; g_s.fishAirStand = true;
            g_s.fishTakeout = false; g_s.fishTpToShore = false;
            write_fish_cmd();
        }
        if (needEat) {
            FILE *f = petit::OpenWrite("PetitEatCmd.txt");
            if (f) {
                fputs("enabled=0\nauto=1\nfood=0\nthreshold=60\ncount=1\ncooldown=2500\n", f);
                fclose(f);
                petit::CommitWrite("PetitEatCmd.txt");
            }
        }
        if (needChar) { write_char_cmd(); }
        if (needSkip) { write_skip_cmd(); }
        if (needChatW) { write_chatwatch_cmd(); }
        if (needCollect || needFish || needEat || needChar) {
            petit::Log("[Panel] 配置契约自愈：collect=%d fish=%d eat=%d char=%d skip=%d chat=%d",
                       needCollect ? 1 : 0, needFish ? 1 : 0, needEat ? 1 : 0, needChar ? 1 : 0,
                       needSkip ? 1 : 0, needChatW ? 1 : 0);
        }
    }
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            load_collect_status();
            load_bug_status();
            load_fish_status();
            load_char_status();
            load_chatwatch_status();
            load_perf_probe();
        load_eat_status();
            g_lastSync = mono_ms();
        }
    }
    return nullptr;
}

// ============================================================================
//  UI 尺寸基准
//
//  ImGui 的 DisplaySize 就是物理像素（这台机是 2400x1080），而界面上写死的
//  「按钮宽高 / 字号」都是按 1080p 参考高度给的像素值。
//  v1.2.0 那版字号是 26px，手感正常；v2.0.0 为了把 8 个页签塞进一个小窗口，
//  字号被压到 17px、按钮高只有 34px，真机反馈「按钮和文字都太小」。
//
//  这里统一放大回 v1.2.0 的手感：
//    · 字号      17 -> 26（见 VulkanUI.cpp 的 AddFontFromMemoryTTF）
//    · 控件尺寸  所有写死的像素值走 U(w,h)，统一乘 kUiK
//    · 窗口 / 页签 / 悬浮「菜单」按钮同步放大（见 draw_window）
//  以后要整体调大调小，只改 kUiK 和 VulkanUI.cpp 里那一个字号即可。
// ============================================================================
static constexpr float kUiK = 1.5f;
static inline ImVec2 U(float w, float h) { return ImVec2(w * kUiK, h * kUiK); }

// ============================================================================
//  风格（与既有菜单同一套奶油白 + 焦糖色）
// ============================================================================
struct StyleGuard {
    int colors;
    int vars;

    explicit StyleGuard(float S) {
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(247 / 255.f, 242 / 255.f, 231 / 255.f, 0.97f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(203 / 255.f, 188 / 255.f, 162 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(58 / 255.f, 58 / 255.f, 56 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4(150 / 255.f, 145 / 255.f, 138 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_CheckMark, ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(226 / 255.f, 214 / 255.f, 192 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(210 / 255.f, 196 / 255.f, 170 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(200 / 255.f, 186 / 255.f, 160 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(180 / 255.f, 122 / 255.f, 60 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(226 / 255.f, 214 / 255.f, 192 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(210 / 255.f, 196 / 255.f, 170 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(226 / 255.f, 214 / 255.f, 192 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(210 / 255.f, 196 / 255.f, 170 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(200 / 255.f, 186 / 255.f, 160 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_TitleBg, ImVec4(238 / 255.f, 231 / 255.f, 216 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(238 / 255.f, 231 / 255.f, 216 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Tab, ImVec4(233 / 255.f, 224 / 255.f, 206 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_TabHovered, ImVec4(214 / 255.f, 199 / 255.f, 172 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_TabSelected, ImVec4(226 / 255.f, 214 / 255.f, 192 / 255.f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(238 / 255.f, 231 / 255.f, 216 / 255.f, 1.0f));
        colors = 22;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f * S);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f * S);
        ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 3.0f * S);
        // 字号放大到 26 之后，内边距/间距同比放宽一点，否则按钮挨得太挤
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18 * S, 16 * S));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(14 * S, 12 * S));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14 * S, 10 * S));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f * S);
        vars = 7;
    }

    ~StyleGuard() {
        ImGui::PopStyleVar(vars);
        ImGui::PopStyleColor(colors);
    }
};

std::string version_text() {
    return "星布谷地 安卓版 · PC 功能全移植";
}

// ============================================================================
//  各页签
// ============================================================================
// ---------------------------------------------------------------------------
//  写死的功能门槛：每个功能页开头都过这一关，没过就画红字并给个「去卡密页」按钮。
//  fail-closed —— 服务器没下发这个功能位就绝对进不去，客户端没有任何本地解锁入口。
// ---------------------------------------------------------------------------
bool require_feature(const char *name, const char *label) {
    if (petitauth::Gate(name)) return true;

    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 0.42f, 0.35f, 1.0f));
    if (petitauth::State() == petitauth::AUTH_OK)
        ImGui::Text("× 该功能未开通：%s", label);
    else
        ImGui::Text("× 尚未授权：%s", label);
    ImGui::PopStyleColor();

    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.55f, 0.55f, 1.0f));
    ImGui::TextWrapped("请切到「卡密」页输入卡密登录；能开哪些功能由服务器下发，"
                       "客户端无法自行解锁。");
    ImGui::PopStyleColor();

    if (ImGui::Button("去卡密页##goto_lic", U(140, 38))) g_s.selTab = 0;
    return false;
}

// 卡密页（对齐 PC 版：状态横幅 / 卡密输入 / 机器码 / 类型到期 / 服务器公告 / 功能位列表）
void tab_license() {
    const int st = petitauth::State();
    const bool ok = petitauth::IsOk();

    // ---- 状态横幅 ----
    {
        ImVec4 col(0.70f, 0.72f, 0.78f, 1.0f);
        const char *txt = "○ 未登录";
        switch (st) {
            case petitauth::AUTH_WORKING: col = ImVec4(0.95f, 0.80f, 0.35f, 1.0f); txt = "… 登录中…"; break;
            case petitauth::AUTH_OK:      col = ImVec4(0.20f, 0.72f, 0.38f, 1.0f); txt = "● 已授权"; break;
            case petitauth::AUTH_FAILED:  col = ImVec4(1.00f, 0.42f, 0.35f, 1.0f); txt = "× 登录失败"; break;
            case petitauth::AUTH_EXPIRED: col = ImVec4(1.00f, 0.60f, 0.30f, 1.0f); txt = "× 卡密已到期"; break;
            case petitauth::AUTH_REVOKED: col = ImVec4(1.00f, 0.35f, 0.35f, 1.0f); txt = "× 授权已吊销"; break;
            default: break;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, col);
        ImGui::TextUnformatted(txt);
        ImGui::PopStyleColor();
        const char *msg = petitauth::Message();
        if (msg && msg[0]) {
            ImGui::SameLine();
            ImGui::TextUnformatted(msg);
        }
    }

    ImGui::Separator();

    // ---- 卡密输入 ----
    // 注意：ImGui 这层只有鼠标事件（触摸层转发），没有字符输入通道，
    // 真机上 InputText 打不出字。所以点「输入卡密…」弹系统键盘对话框，
    // 输入完由 Java 侧回调 native 写入 PetitAuth。
    ImGui::TextUnformatted("卡密");
    {
        const char *cur = petitauth::Card();
        ImGui::SameLine();
        if (cur && cur[0]) ImGui::TextUnformatted(cur);
        else ImGui::TextDisabled("（未填写）");
    }
    if (ImGui::Button("输入卡密…##inputcard", U(150, 40))) panelui::ShowCardDialog();
    ImGui::SameLine();
    if (ImGui::Button("登录##login", U(100, 40))) {
        if (petitauth::Card()[0]) petitauth::RequestLogin();
        else panelui::ShowCardDialog();
    }
    ImGui::SameLine();
    if (ImGui::Button("退出##logout", U(100, 40))) petitauth::Logout();

    // ---- 机器码 / 类型 / 到期 ----
    ImGui::TextUnformatted("机器码");
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.20f, 0.45f, 0.75f, 1.0f));
    ImGui::TextUnformatted(petitauth::Hwid());
    ImGui::PopStyleColor();

    {
        const char *km = petitauth::KmType();
        const char *exp = petitauth::ExpiresAt();
        if (km && km[0]) {
            ImGui::TextUnformatted("类型");
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.20f, 0.45f, 0.75f, 1.0f));
            ImGui::TextUnformatted(km);
            ImGui::PopStyleColor();
        }
        if (exp && exp[0]) {
            ImGui::TextUnformatted("到期");
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.85f, 0.60f, 0.10f, 1.0f));
            ImGui::TextUnformatted(exp);
            ImGui::PopStyleColor();
        }
    }

    ImGui::Separator();

    // ---- 服务器公告（PC 同款：橙色标题 + 可滚动子窗口，最长 4KB）----
    {
        const char *notice = petitauth::Notice();
        if (notice && notice[0]) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.85f, 0.50f, 0.15f, 1.0f));
            ImGui::TextUnformatted("【服务器公告】");
            ImGui::PopStyleColor();
            if (ImGui::BeginChild("##notice", U(0, 140), true,
                                  ImGuiWindowFlags_AlwaysVerticalScrollbar)) {
                ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x - 8.0f);
                ImGui::TextUnformatted(notice);
                ImGui::PopTextWrapPos();
            }
            ImGui::EndChild();
            ImGui::Separator();
        }
    }

    // ---- 服务器下发的功能位（唯一的功能来源）----
    ImGui::TextUnformatted("服务器下发的功能位");
    if (!ok) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.55f, 0.55f, 1.0f));
        ImGui::TextWrapped("（未授权，功能位为空 —— 所有功能页都会被锁）");
        ImGui::PopStyleColor();
    } else {
        const int n = petitauth::FeatureCount();
        for (int i = 0; i < n; i++) {
            const char *fe = petitauth::Feature(i);
            if (!fe || !fe[0]) continue;
            if (i % 3) ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.15f, 0.65f, 0.35f, 1.0f));
            ImGui::Text("√ %s", fe);
            ImGui::PopStyleColor();
        }
        if (n == 0) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.85f, 0.60f, 0.15f, 1.0f));
            ImGui::TextWrapped("卡密有效但服务器没有下发任何功能位，请联系管理员开通。");
            ImGui::PopStyleColor();
        }
    }

    ImGui::Separator();
    if (ImGui::Button("重新登录##relogin", U(130, 0))) petitauth::Relogin();
    ImGui::SameLine();
    if (ImGui::Button("刷新状态##authfresh", U(130, 0))) petitauth::Tick();
    ImGui::SameLine();
    ImGui::TextDisabled("登录/续期在后台线程，不卡面板");
}

void tab_time() {
    static bool s_inited = false;
    static bool enabled = false;
    static float speed = 3.0f;
    if (!s_inited) {
        const ta::Status st = ta::GetStatus();
        enabled = st.enabled;
        speed = st.speed;
        s_inited = true;
    }

    if (ImGui::Checkbox("启用加速##t_en", &enabled)) {
        ta::SetEnabled(enabled);
        ta::PersistConfig();
    }
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 60);
    if (ImGui::SliderFloat("##speed", &speed, 1.0f, 20.0f, "%.1f x")) ta::SetSpeed(speed);
    if (ImGui::IsItemDeactivatedAfterEdit()) ta::PersistConfig();

    ImGui::TextDisabled("快捷");
    ImGui::SameLine();
    if (ImGui::Button("2x##q2")) { speed = 2; ta::SetSpeed(2); ta::PersistConfig(); }
    ImGui::SameLine();
    if (ImGui::Button("3x##q3")) { speed = 3; ta::SetSpeed(3); ta::PersistConfig(); }
    ImGui::SameLine();
    if (ImGui::Button("5x##q5")) { speed = 5; ta::SetSpeed(5); ta::PersistConfig(); }
    ImGui::SameLine();
    if (ImGui::Button("10x##q10")) { speed = 10; ta::SetSpeed(10); ta::PersistConfig(); }

    ImGui::Separator();
    const ta::Status st = ta::GetStatus();
    char buf[256];
    snprintf(buf, sizeof(buf), "%s %.1f x   引擎 %llu / 托管 %llu",
             st.enabled ? "加速中" : "已停止", (double) st.speed,
             (unsigned long long) st.engineCalls, (unsigned long long) st.managedCalls);
    ImGui::TextColored(ImVec4(32 / 255.f, 96 / 255.f, 132 / 255.f, 1.0f), "%s", buf);
    snprintf(buf, sizeof(buf), "GOT 补丁 %d 个模块 · 实测 %.2f x", st.patchedModules,
             st.observedRatio);
    ImGui::TextDisabled("%s", buf);

    // ------------------------------------------------------------------
    //  自动吃食物（体力）—— 对齐 PC「时间」页的 eat_ui
    //  脚本契约：PetitEatCmd.txt = enabled / auto / food / threshold(%) / count / cooldown
    //  状态：PetitEatStatus.txt = 单行 "stamina= max= pct= gate= rule= food=[..] eaten= ..."
    // ------------------------------------------------------------------
    ImGui::Separator();
    ImGui::TextColored(ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f), "自动吃食物（体力）");
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        bool eatDirty = false;
        eatDirty |= ImGui::Checkbox("启用自动吃食物##eat_on", &g_s.eatEnabled);
        ImGui::SameLine();
        if (g_s.eatCur >= 0 && g_s.eatMax > 0) {
            const bool hungry = (g_s.eatGate == "hungry");
            ImGui::TextColored(hungry ? ImVec4(0.98f, 0.72f, 0.32f, 1.0f)
                                      : ImVec4(0.42f, 0.92f, 0.55f, 1.0f),
                               "体力 %d/%d (%d%%)", g_s.eatCur, g_s.eatMax, g_s.eatPct);
            ImGui::SameLine();
            ImGui::TextColored(hungry ? ImVec4(0.98f, 0.72f, 0.32f, 1.0f)
                                      : ImVec4(0.55f, 0.72f, 0.92f, 1.0f),
                               "%s", hungry ? "该吃了" : "不用吃");
        } else {
            ImGui::TextDisabled("体力 --（PetitEat 还没跑起来 / 未授权）");
        }

        ImGui::SetNextItemWidth(U(260, 0).x);
        eatDirty |= ImGui::SliderInt("体力低于该百分比开始吃##eat_th", &g_s.eatThreshold, 5, 95);
        ImGui::SameLine();
        if (ImGui::Button("阈值=满格##eat_full", U(120, 34))) {
            g_s.eatThreshold = 95;
            eatDirty = true;
        }
        eatDirty |= ImGui::Checkbox("自动选食物（游戏给什么吃什么）##eat_auto", &g_s.eatAuto);
        ImGui::SetNextItemWidth(U(220, 0).x);
        if (ImGui::InputInt("食物 cfgId（关自动时用）##eat_food", &g_s.eatFood, 1, 100)) eatDirty = true;
        if (eatDirty) write_eat_cmd();

        if (ImGui::Button("探测##eat_probe", U(96, 34))) write_eat_cmd(true, false);
        ImGui::SameLine();
        if (ImGui::Button("吃一个(测试)##eat_once", U(150, 34))) write_eat_cmd(false, true);
        ImGui::SameLine();
        if (ImGui::Button("刷新##eat_re", U(96, 34))) load_eat_status();

        ImGui::Text("已吃 %d · 尝试 %d · 失败 %d", g_s.eatEaten, g_s.eatTries, g_s.eatFails);
        if (!g_s.eatRule.empty()) ImGui::TextDisabled("规则 %s · 门控 %s", g_s.eatRule.c_str(),
                                                     g_s.eatGate.empty() ? "-" : g_s.eatGate.c_str());
        if (!g_s.eatFoodList.empty()) ImGui::TextDisabled("候选食物 %s", g_s.eatFoodList.c_str());
        if (!g_s.eatMsg.empty()) ImGui::TextDisabled("%s", g_s.eatMsg.c_str());
    }

    // ------------------------------------------------------------------
    //  加速生效范围 / 墙钟（现场验证「加速没效果」到底是哪一层时间源）
    //  实测：日志里已确认我们的时钟被改写 8000 次/秒、倍率 11.5x 命中，
    //  但游戏内时间不变 → 大概率游戏读的是墙钟或未覆盖模块。
    // ------------------------------------------------------------------
    ImGui::Separator();
    {
        static bool sWc = false, sGlobal = false, sInit = false;
        if (!sInit) {
            sInit = true;
            const ta::Status st0 = ta::GetStatus();
            sWc = st0.wallClock;
            sGlobal = !st0.engineOnly;
        }
        if (ImGui::Checkbox("系统墙钟也加速（wall_clock，登录可能受影响）##ta_wc", &sWc)) {
            ta::SetWallClock(sWc);
            ta::PersistConfig();
            petit::Log("[Panel] wall_clock -> %d", sWc ? 1 : 0);
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("全局范围（所有模块）##ta_glob", &sGlobal)) {
            ta::SetEngineOnly(!sGlobal);
            ta::PersistConfig();
            petit::Log("[Panel] scope -> %s", sGlobal ? "global" : "engine");
        }
        if (ImGui::Button("强力加速 30x##ta_30", U(140, 34))) {
            ta::SetSpeed(30.0f);
            ta::PersistConfig();
        }
        ImGui::SameLine();
        if (ImGui::Button("重读配置##ta_reload", U(130, 34))) ta::ReloadConfig();
        ImGui::TextDisabled("先开「系统墙钟」+「全局范围」再看游戏内时间是否变快；");
        ImGui::TextDisabled("若仍未变快 → 游戏用的是服务器时间，需要在协议层做（另做）。");
    }

    // ------------------------------------------------------------------
    //  掉帧探针（PC「时间」页同名折叠区）：PetitPerf.txt 原文 + 一键刷新
    // ------------------------------------------------------------------
    ImGui::Separator();
    if (ImGui::TreeNode("掉帧探针（每脚本耗时 ms）##perf")) {
        ImGui::TextDisabled("batch=本拍所有脚本总耗时；gated>0 且 runs=0 表示未授权被拦");
        if (ImGui::BeginChild("##perf_body", ImVec2(0, U(200, 0).y), true)) {
            ImGui::TextUnformatted(g_s.perfText.empty()
                                       ? "（还没生成；脚本跑起来后约 18 秒出现）"
                                       : g_s.perfText.c_str());
        }
        ImGui::EndChild();
        if (ImGui::Button("刷新##perf_re", U(110, 34))) load_perf_probe();
        ImGui::SameLine();
        if (ImGui::Button("省电档##perf_eco", U(110, 34))) {
            g_s.luaPreset = 1;
            write_lua_cfg_preset(1);
            luahost::Reload();
        }
        ImGui::TreePop();
    }
}

void tab_collect() {
    std::lock_guard<std::mutex> lk(g_mtx);
    bool dirty = false;
    dirty |= ImGui::Checkbox("自动采集##c_en", &g_s.collectEnabled);
    dirty |= ImGui::Checkbox("自动传送物资点##c_tp", &g_s.collectTeleport);
    ImGui::SameLine();
    dirty |= ImGui::Checkbox("自动拾取##c_pick", &g_s.collectPickup);

    if (ImGui::CollapsingHeader("采集项目##items", ImGuiTreeNodeFlags_DefaultOpen)) {
        dirty |= ImGui::Checkbox("杂草##i1", &g_s.itemGrass);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("雏菊##i2", &g_s.itemDaisy);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("李子##i3", &g_s.itemPlum);
        dirty |= ImGui::Checkbox("摇李子##i4", &g_s.itemShake);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("金针菇##i5", &g_s.itemMush);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("贝壳##i6", &g_s.itemShell);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("珊瑚##i7", &g_s.itemCoral);
    }

    // ---- 范围采集（不传送 · 2 米内）：PC 版把这些放在「采集」页 ----
    if (ImGui::CollapsingHeader("范围采集（不传送 · 2 米内）##rm_sec",
                                ImGuiTreeNodeFlags_DefaultOpen)) {
        dirty |= ImGui::Checkbox("启用范围采集##rm_on", &g_s.collectRadiusMode);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("花##rm_f", &g_s.itemFlower);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("草##rm_g", &g_s.itemGrass2);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("农作物##rm_c", &g_s.itemCrop);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("拾取物品##rm_p", &g_s.itemPickupNew);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("区域拾取##rm_ap", &g_s.itemAreapick);
        ImGui::SetNextItemWidth(U(190, 0).x);
        dirty |= ImGui::SliderFloat("半径##rm_r", &g_s.collectRadius, 0.5f, 20.0f, "%.1f m");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(U(170, 0).x);
        dirty |= ImGui::SliderFloat("动画倍速##rm_a", &g_s.collectAnimSpeed, 1.0f, 10.0f, "%.1fx");
        ImGui::SetNextItemWidth(U(190, 0).x);
        dirty |= ImGui::SliderInt("脚本 tick(ms)##rm_t", &g_s.collectTickMs, 20, 300);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("多目标传送##rm_tp", &g_s.tpMulti);
    }

    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 70);
    dirty |= ImGui::SliderFloat("##tpiv", &g_s.tpInterval, 0.3f, 15.0f, "%.1f 秒");
    ImGui::SameLine();
    if (ImGui::Button("刷新##crefresh")) write_collect_cmd(false, true, false);

    if (ImGui::Button("开始采集##cstart", U(96, 34))) {
        g_s.collectEnabled = true;
        g_s.catchEnabled = false;
        write_collect_cmd(false, false, false);
    }
    ImGui::SameLine();
    if (ImGui::Button("停止##cstop", U(76, 34))) {
        g_s.collectEnabled = false;
        g_s.catchEnabled = false;
        write_collect_cmd(false, false, false);
    }
    ImGui::SameLine();
    if (ImGui::Button("采集一次##conce", U(96, 34))) write_collect_cmd(true, false, false);
    ImGui::SameLine();
    if (ImGui::Button("重置##creset", U(72, 34))) write_collect_cmd(false, false, true);

    if (dirty) write_collect_cmd();

    ImGui::Separator();
    ImGui::Text("附近 %d   已采 %d   拾取 %d   尝试 %d   传送 %d",
                g_s.colNearby, g_s.colDone, g_s.colPicked, g_s.colTries, g_s.colTps);
    if (!g_s.colMsg.empty()) ImGui::TextDisabled("%s", g_s.colMsg.c_str());
    // ---- 范围采集实时状态（PC v15 脚本写的 rm_*）----
    if (g_s.rmCollected || g_s.rmFail || g_s.rmOutOfRange || !g_s.rmLastNm.empty()) {
        ImGui::Text("范围采集：成功 %d · 失败 %d · 超出半径 %d", g_s.rmCollected, g_s.rmFail,
                    g_s.rmOutOfRange);
        if (g_s.targetCount > 0 && ImGui::TreeNode("附近目标明细##c_targets")) {
            for (int ti = 0; ti < g_s.targetCount && ti < 32; ti++) {
                ImGui::TextDisabled("%d. %s", ti + 1, g_s.targets[ti].c_str());
            }
            ImGui::TreePop();
        }
        if (!g_s.rmLastNm.empty()) {
            ImGui::TextDisabled("最近目标：%s%s%s", g_s.rmLastNm.c_str(),
                                g_s.rmLast.empty() ? "" : " · ", g_s.rmLast.c_str());
        }
        // interact_data 为空是「游戏侧当前地图不提供交互」，不是脚本坏了
        // （PC 端源码注释里确认过同一现象）。
        if (g_s.rmLast.find("no-interact-data") != std::string::npos) {
            ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.2f, 1.0f),
                               "该物件当前地图不可交互（游戏 _interact_data 为空）——"
                               "换物件 / 离开教程期再试");
        }
    }

    if (ImGui::BeginChild("##tgtlist", U(0, 120), true)) {
        for (int i = 0; i < g_s.targetCount; i++)
            ImGui::Text("%2d. %s", i + 1, g_s.targets[i].c_str());
        if (g_s.targetCount == 0) ImGui::TextDisabled("（暂无目标，开采集后脚本会写进来）");
    }
    ImGui::EndChild();
}

void tab_fish() {
    std::lock_guard<std::mutex> lk(g_mtx);
    bool dirty = false;
    dirty |= ImGui::Checkbox("自动钓鱼##f_en", &g_s.fishEnabled);
    dirty |= ImGui::Checkbox("自动抛竿(定位+传送+抛)##f_cast", &g_s.fishAutocast);
    ImGui::SameLine();
    dirty |= ImGui::Checkbox("自动提竿##f_pull", &g_s.fishAutopull);
    dirty |= ImGui::Checkbox("目标超 8m 自动靠近##f_approach", &g_s.fishTeleport);
    ImGui::SameLine();
    dirty |= ImGui::Checkbox("自动传送到鱼点##f_tp", &g_s.fishTpToShore);
    dirty |= ImGui::Checkbox("秒上鱼（状态直调）##f_direct", &g_s.fishDirect);

    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 70);
    dirty |= ImGui::SliderInt("##frange", &g_s.fishRange, 2, 60, "范围 %d m");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 70);
    dirty |= ImGui::SliderInt("##fcd", &g_s.fishCooldown, 200, 5000, "节奏 %d ms");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 110);
    dirty |= ImGui::InputInt("##fmax", &g_s.fishMaxFish, 1, 10);
    ImGui::SameLine();
    ImGui::TextDisabled("最多几条(0=不限)");

    // ---- PC 钓鱼页那几个一次性按钮 ----
    if (ImGui::Button("跑一竿##f_once", U(96, 34))) write_fish_cmd(true, false, false, false);
    ImGui::SameLine();
    if (ImGui::Button("秒上鱼##f_instant", U(96, 34))) write_fish_cmd(false, false, false, true);
    ImGui::SameLine();
    if (ImGui::Button("取鱼竿##f_takeout", U(96, 34))) write_fish_cmd(false, false, false, false, true);
    ImGui::SameLine();
    if (ImGui::Button("API体检##f_probe", U(104, 34))) write_fish_cmd(false, false, false, false, false, true);
    ImGui::SameLine();
    if (ImGui::Button("诊断转储##f_diag", U(104, 34))) write_fish_cmd(false, true, false, false);
    ImGui::SameLine();
    if (ImGui::Button("重置##f_reset", U(76, 34))) write_fish_cmd(false, false, true, false);

    if (ImGui::Button("开始钓鱼##fstart", U(96, 34))) {
        g_s.fishEnabled = true;
        write_fish_cmd();
    }
    ImGui::SameLine();
    if (ImGui::Button("停止##fstop", U(76, 34))) {
        g_s.fishEnabled = false;
        write_fish_cmd();
    }
    ImGui::SameLine();
    if (ImGui::Button("刷新状态##f_re", U(110, 34))) load_fish_status();

    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    if (ImGui::InputText("##fkw", g_s.fishKeyword, sizeof(g_s.fishKeyword))) dirty = true;

    if (ImGui::TreeNode("时序参数（卡顿 / 丢鱼就调这里）##f_timing")) {
        ImGui::SetNextItemWidth(U(230, 0).x);
        if (ImGui::SliderInt("咬钩等待(ms)##f_bite", &g_s.fishBiteMs, 80, 1200)) write_fish_cmd();
        ImGui::SetNextItemWidth(U(230, 0).x);
        if (ImGui::SliderInt("抛竿按住(ms)##f_cast2", &g_s.fishCastHoldMs, 100, 1500)) write_fish_cmd();
        ImGui::SetNextItemWidth(U(230, 0).x);
        if (ImGui::SliderInt("收线按住(ms)##f_pull2", &g_s.fishPullHoldMs, 100, 1500)) write_fish_cmd();
        ImGui::SetNextItemWidth(U(230, 0).x);
        if (ImGui::SliderInt("QTE 窗口(ms)##f_qte", &g_s.fishQteMs, 60, 600)) write_fish_cmd();
        ImGui::SetNextItemWidth(U(230, 0).x);
        if (ImGui::SliderInt("扫描间隔(拍)##f_scan", &g_s.fishScanEvery, 1, 10)) write_fish_cmd();
        ImGui::SetNextItemWidth(U(230, 0).x);
        if (ImGui::SliderInt("停竿等待(ms)##f_settle", &g_s.fishSettleMs, 100, 2000)) write_fish_cmd();
        if (ImGui::Checkbox("固定朝向##f_pin", &g_s.fishPinFace)) write_fish_cmd();
        ImGui::SameLine();
        if (ImGui::Checkbox("行走朝向##f_walk", &g_s.fishWalkFace)) write_fish_cmd();
        ImGui::SameLine();
        ImGui::TextDisabled("空中站立：该分支在原脚本里是坏的（引用未定义函数），安卓已禁用");
        ImGui::SetNextItemWidth(U(200, 0).x);
        int tpm = g_s.fishTpMode;
        if (ImGui::Combo("传送模式##f_tpm", &tpm, "自动\0仅落点\0运动学\0")) {
            g_s.fishTpMode = tpm;
            write_fish_cmd();
        }
        ImGui::TreePop();
    }

    if (dirty) write_fish_cmd();

    ImGui::Separator();
    ImGui::Text("附近 %d · 目标 %d · 上钩 %d · 尝试 %d · 抛竿 %d/%d",
                g_s.fishNearby, g_s.fishTargets, g_s.fishCaught, g_s.fishAttempts,
                g_s.fishCastOk, g_s.fishCastFail);
    ImGui::Text("秒上鱼 %d 次 · 取竿 %d 次 · 状态 %s", g_s.fishInstantOk, g_s.fishRodOk,
                g_s.fishRunning ? "运行中" : "停止");
    if (!g_s.fishPhase.empty())
        ImGui::TextColored(ImVec4(32 / 255.f, 96 / 255.f, 132 / 255.f, 1.f), "%s", g_s.fishPhase.c_str());
    if (!g_s.fishLast.empty()) ImGui::TextDisabled("%s", g_s.fishLast.c_str());

    if (g_s.fishTargetCount > 0 && ImGui::TreeNode("附近鱼点明细##f_targets")) {
        for (int i = 0; i < g_s.fishTargetCount && i < 32; i++)
            ImGui::TextDisabled("%d. %s", i + 1, g_s.fishTargetList[i].c_str());
        ImGui::TreePop();
    }

    // ---- 关键日志（排障用）：PC 钓鱼页同款 ----
    if (ImGui::TreeNode("关键日志（排障用）##f_log")) {
        static std::string s_log;
        if (ImGui::Button("读取日志##f_log_load", U(120, 34))) {
            FILE *fp = petit::Fopen("PetitFish.log", "rb");
            if (fp) {
                fseek(fp, 0, SEEK_END);
                const long len = ftell(fp);
                const long want = 6144;
                long start = len > want ? len - want : 0;
                fseek(fp, start, SEEK_SET);
                s_log.resize((size_t) (len - start));
                const size_t rd = fread(&s_log[0], 1, s_log.size(), fp);
                fclose(fp);
                s_log.resize(rd);
            } else {
                s_log = "（还没有 PetitFish.log）";
            }
        }
        if (ImGui::BeginChild("##f_log_body", ImVec2(0, U(180, 0).y), true))
            ImGui::TextUnformatted(s_log.empty() ? "（点「读取日志」）" : s_log.c_str());
        ImGui::EndChild();
        ImGui::TreePop();
    }
}

void tab_seahunt() {
    std::lock_guard<std::mutex> lk(g_mtx);
    bool dirty = false;
    dirty |= ImGui::Checkbox("自动赶海##s_en", &g_s.catchEnabled);
    dirty |= ImGui::Checkbox("传送到捕捉位置##s_tp", &g_s.catchTp);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 70);
    dirty |= ImGui::SliderFloat("##siv", &g_s.catchInterval, 0.3f, 15.0f, "%.1f 秒");

    if (ImGui::CollapsingHeader("海产##sealist", ImGuiTreeNodeFlags_DefaultOpen)) {
        dirty |= ImGui::Checkbox("海胆##s1", &g_s.ghHaidan);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("海菠萝##s2", &g_s.ghHaiboluo);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("寄居蟹##s3", &g_s.ghJijuxie);
        dirty |= ImGui::Checkbox("招潮蟹##s4", &g_s.ghZhaochaoxie);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("青白招潮蟹##s5", &g_s.ghQingbaizhaochao);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("长毛龙虾##s6", &g_s.ghChangmaolongxia);
        dirty |= ImGui::Checkbox("锦绣龙虾##s7", &g_s.ghJinxiulongxia);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("虎纹对虾##s8", &g_s.ghHuwenduixia);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("胜利黎明蟹##s9", &g_s.ghShengliliming);
        dirty |= ImGui::Checkbox("正直爱洁蟹##s10", &g_s.ghZhengzhiaijie);
        ImGui::SameLine();
        dirty |= ImGui::Checkbox("普通黄岛蟹##s11", &g_s.ghPutonghuangdao);
    }

    if (ImGui::Button("开始赶海##s_start", U(96, 34))) {
        g_s.catchEnabled = true;
        g_s.collectEnabled = false;
        write_collect_cmd();
    }
    ImGui::SameLine();
    if (ImGui::Button("停止##s_stop", U(76, 34))) {
        g_s.catchEnabled = false;
        write_collect_cmd();
    }
    if (dirty) write_collect_cmd();

    ImGui::Separator();
    ImGui::Text("附近 %d   已抓 %d", g_s.catchNear, g_s.catchCaught);
}

void tab_bug() {
    std::lock_guard<std::mutex> lk(g_mtx);
    bool dirty = false;
    dirty |= ImGui::Checkbox("自动捕虫##b_en", &g_s.bugEnabled);
    dirty |= ImGui::Checkbox("自动装备捕虫网##b_net", &g_s.bugAutonet);
    ImGui::SameLine();
    dirty |= ImGui::Checkbox("记住的网 id 生效##b_useid", &g_s.bugUseNetId);
    ImGui::SameLine();
    dirty |= ImGui::Checkbox("自动传送虫点##b_tp", &g_s.bugTeleport);
    dirty |= ImGui::Checkbox("直接发捕捉请求##b_direct", &g_s.bugDirect);
    ImGui::SameLine();
    dirty |= ImGui::Checkbox("无虫巡逻##b_patrol", &g_s.bugPatrol);

    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 70);
    dirty |= ImGui::SliderInt("##brange", &g_s.bugRange, 2, 40, "范围 %d m");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 70);
    dirty |= ImGui::SliderInt("##bcd", &g_s.bugCooldown, 300, 5000, "节奏 %d ms");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 110);
    dirty |= ImGui::InputInt("##bnetid", &g_s.bugNetId, 1, 10);
    ImGui::SameLine();
    if (ImGui::Button("记住当前工具##b_remember")) g_s.bugNetId = g_s.bugToolId > 0 ? g_s.bugToolId : g_s.bugNetId;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    dirty |= ImGui::InputText("##bkw", g_s.bugKeyword, sizeof(g_s.bugKeyword));

    if (ImGui::Button("开始捕虫##b_start", U(96, 34))) {
        g_s.bugEnabled = true;
        write_bug_cmd();
    }
    ImGui::SameLine();
    if (ImGui::Button("停止##b_stop", U(76, 34))) {
        g_s.bugEnabled = false;
        write_bug_cmd();
    }
    ImGui::SameLine();
    if (ImGui::Button("捕虫一次##b_once", U(96, 34))) write_bug_cmd(true, false, false);
    ImGui::SameLine();
    if (ImGui::Button("重置##b_reset", U(76, 34))) write_bug_cmd(false, false, true);
    if (dirty) write_bug_cmd();

    ImGui::Separator();
    ImGui::Text("附近 %d   虫点 %d   已捕 %d   尝试 %d   工具ID %d", g_s.bugNearby, g_s.bugBugs,
                g_s.bugCaught, g_s.bugAttempts, g_s.bugToolId);
    if (!g_s.bugPhase.empty()) ImGui::TextColored(ImVec4(32/255.f,96/255.f,132/255.f,1.f), "%s", g_s.bugPhase.c_str());
    if (!g_s.bugLast.empty()) ImGui::TextDisabled("%s", g_s.bugLast.c_str());

    if (ImGui::BeginChild("##buglist", U(0, 110), true)) {
        for (int i = 0; i < g_s.bugTargetCount; i++)
            ImGui::Text("%2d. %s", i + 1, g_s.bugTargets[i].c_str());
        if (g_s.bugTargetCount == 0) ImGui::TextDisabled("（暂无虫点）");
    }
    ImGui::EndChild();
}

// 虚拟方向键：按下写 keys 文件，抬起清除
bool vbtn(const char *label, std::atomic<bool> &flag, ImVec2 size) {
    ImGui::Button(label, size);
    const bool active = ImGui::IsItemActive();
    flag = active;
    return active;
    // ---- 状态明细（脚本写的 PetitBugStatus.txt）----
    ImGui::Separator();
    ImGui::TextColored(ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f), "运行状态");
    ImGui::Text("附近 %d · 已捕 %d/%d · 工具 %d", g_s.bugNearby, g_s.bugCaught, g_s.bugAttempts,
                g_s.bugToolId);
    if (!g_s.bugPhase.empty()) ImGui::TextDisabled("阶段：%s", g_s.bugPhase.c_str());
    if (!g_s.bugLast.empty()) ImGui::TextDisabled("最近：%s", g_s.bugLast.c_str());

}

void tab_char() {
    std::lock_guard<std::mutex> lk(g_mtx);
    bool dirty = false;
    dirty |= ImGui::Checkbox("超人模式##h_en", &g_s.charEnabled);
    ImGui::SameLine();
    dirty |= ImGui::Checkbox("无碰撞##h_noclip", &g_s.charNoclip);
    ImGui::SameLine();
    dirty |= ImGui::Checkbox("零重力##h_zerog", &g_s.charZeroG);
    dirty |= ImGui::Checkbox("水平飞行##h_fly", &g_s.charFlyH);

    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 70);
    dirty |= ImGui::SliderInt("##hup", &g_s.charUp, 1, 60, "上升 %d m/s");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 70);
    dirty |= ImGui::SliderInt("##hdown", &g_s.charDown, 1, 60, "下降 %d m/s");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 70);
    dirty |= ImGui::SliderInt("##hhoriz", &g_s.charHoriz, 1, 80, "水平 %d m/s");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 70);
    dirty |= ImGui::SliderFloat("##hboost", &g_s.charBoost, 1.0f, 10.0f, "加速 %.1f x");
    if (dirty) write_char_cmd();

    ImGui::Separator();
    // ---- PC「人物」页那排一次性按钮 ----
    if (ImGui::Button("开始飞行##h_flyon", U(110, 34))) {
        g_s.charEnabled = true;
        g_s.charFlyH = true;
        write_char_cmd("fly");
    }
    ImGui::SameLine();
    if (ImGui::Button("停止##h_flyoff", U(76, 34))) {
        g_s.charEnabled = false;
        g_s.charFlyH = false;
        write_char_cmd("stop");
    }
    ImGui::SameLine();
    if (ImGui::Button("落到地面##h_drop", U(110, 34))) write_char_cmd("drop");
    ImGui::SameLine();
    if (ImGui::Button("取当前坐标##h_pos", U(120, 34))) load_char_status();
    if (ImGui::Button("记录当前位置##h_rec", U(130, 34))) write_char_cmd("record");
    ImGui::SameLine();
    if (ImGui::Button("传送到记录点##h_goto", U(140, 34))) write_char_cmd("gotorec");
    ImGui::SameLine();
    if (ImGui::Button("回退上一位置##h_undo", U(140, 34))) write_char_cmd("undo");

    ImGui::Separator();
    ImGui::TextDisabled("虚拟方向键（PC 上是 空格/Ctrl/Shift/WASD）");
    const ImVec2 bs(58, 48);
    // 上排：Shift(加速)  Space(上升)  Ctrl(下降)
    bool keysChanged = false;
    keysChanged |= vbtn("加速##k_sh", kShift, bs);
    ImGui::SameLine();
    keysChanged |= vbtn("上升##k_sp", kSpace, bs);
    ImGui::SameLine();
    keysChanged |= vbtn("下降##k_ct", kCtrl, bs);
    // 下排：W A S D
    keysChanged |= vbtn("W##k_w", kW, bs);
    ImGui::SameLine();
    keysChanged |= vbtn("A##k_a", kA, bs);
    ImGui::SameLine();
    keysChanged |= vbtn("S##k_s", kS, bs);
    ImGui::SameLine();
    keysChanged |= vbtn("D##k_d", kD, bs);
    // 每帧都调：write_char_keys 内部会和上一次写出的内容比对，
    // 只有按键状态真的变了才落盘。**必须每帧调** —— 松手那一帧 vbtn 返回 false，
    // 如果只在「有变化」时调，文件里会永久留下卡住的键（人物会一直往上飞）。
    (void) keysChanged;
    write_char_keys();

    ImGui::Separator();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    if (ImGui::InputFloat3("##tp", &g_s.charTpX, "%.1f")) write_char_cmd();
    {
        static const char *kModeNames[] = {"自动", "仅落点", "运动学"};
        ImGui::SetNextItemWidth(U(150, 0).x);
        if (ImGui::Combo("传送模式##h_tpmode", &g_s.charTpMode, kModeNames, 3)) {
            write_char_cmd();
        }
        ImGui::SameLine();
        ImGui::TextDisabled("（落点失败/穿不到目标时换「仅落点」）");
    }
    if (ImGui::Button("传送到坐标##h_tp", U(120, 34))) write_char_cmd("tp");
    ImGui::SameLine();
    if (ImGui::Button("记录当前位置##h_rec", U(130, 34))) write_char_cmd("record");
    ImGui::SameLine();
    if (ImGui::Button("取当前坐标##h_cur", U(120, 34))) {
        float x, y, z;
        if (sscanf(g_s.charPos.c_str(), "%f,%f,%f", &x, &y, &z) == 3) {
            g_s.charTpX = x;
            g_s.charTpY = y;
            g_s.charTpZ = z;
            write_char_cmd();
        }
    }
    if (ImGui::Button("传送到记录点##h_goto", U(130, 34))) write_char_cmd("gotorec");
    ImGui::SameLine();
    if (ImGui::Button("回退上一位置##h_undo", U(130, 34))) write_char_cmd("undo");
    ImGui::SameLine();
    if (ImGui::Button("落到地面##h_drop", U(110, 34))) write_char_cmd("drop");
    ImGui::SameLine();
    if (ImGui::Button("重置计数##h_rst", U(110, 34))) write_char_cmd("reset");
    ImGui::Separator();
    // ---- 运行状态（PetitCharStatus.txt）----
    ImGui::Text("模式 %s · 位置 %s", g_s.charMode.empty() ? "-" : g_s.charMode.c_str(),
                g_s.charPos.empty() ? "-" : g_s.charPos.c_str());
    ImGui::Text("传送 %d 次（成功 %d / 失败 %d）· 错误 %d", g_s.charTpCount, g_s.charTpOk,
                g_s.charTpFail, g_s.charErr);
    if (!g_s.charRec.empty()) ImGui::TextDisabled("记录点：%s", g_s.charRec.c_str());
    if (!g_s.charUndo.empty()) ImGui::TextDisabled("回退：%s", g_s.charUndo.c_str());
    if (!g_s.charMsg.empty()) ImGui::TextDisabled("%s", g_s.charMsg.c_str());

    ImGui::Separator();
    ImGui::Text("飞行 %s   模式 %s   传送 %d（成功 %d / 失败 %d）", g_s.charFlying ? "中" : "停",
                g_s.charMode.empty() ? "-" : g_s.charMode.c_str(), g_s.charTpCount, g_s.charTpOk,
                g_s.charTpFail);
    if (!g_s.charPos.empty()) ImGui::Text("坐标 %s", g_s.charPos.c_str());
    if (!g_s.charRec.empty()) ImGui::TextDisabled("记录点 %s", g_s.charRec.c_str());
    if (!g_s.charMsg.empty()) ImGui::TextDisabled("%s", g_s.charMsg.c_str());
}

void tab_misc() {
    // ---- 过检测 ----
    ImGui::TextColored(ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f), "过检测 / 反上报");
    const petitguard::Status gs = petitguard::Snapshot();
    bool guardOn = gs.enabled != 0;
    if (ImGui::Checkbox("启用过检测##g_en", &guardOn)) petitguard::SetEnabled(guardOn);
    ImGui::SameLine();
    ImGui::TextDisabled("%s", gs.installed ? "已安装" : "未安装");
    ImGui::Text("防护 %d 项 · 已拦截 %u 次", gs.hooks, gs.blocked);
    if (ImGui::TreeNode("拦截明细##g_detail")) {
        ImGui::Text("上报域名 %u · 敏感路径 %u · maps 过滤 %u · 反调试 %u", gs.sockBlocked,
                    gs.fileBlocked, gs.mapsFiltered, gs.ptraceBlocked);
        if (gs.last[0]) ImGui::TextDisabled("最近: %s", gs.last);
        ImGui::TreePop();
    }

    ImGui::Separator();
    // ---- Lua 引擎 ----
    ImGui::TextColored(ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f), "脚本引擎（XLua）");
    ImGui::Text("状态 %s · 模式 %s · 脚本 %d · 执行 %d 次", luahost::Ready() ? "就绪" : "等待",
                luahost::ModeText(), luahost::ScriptCount(), luahost::RunCount());
    ImGui::TextDisabled("%s", luahost::Stage());
    if (ImGui::Button("重载脚本##l_reload", U(120, 34))) luahost::Reload();
    ImGui::SameLine();
    static bool luaOn = true;
    if (ImGui::Checkbox("启用脚本 tick##l_en", &luaOn)) luahost::SetEnabled(luaOn);
    ImGui::SameLine();
    if (ImGui::Button("重建配置##l_cfg", U(120, 34))) write_lua_cfg();
    ImGui::SameLine();
    {
        // 三档预设：按钮高亮当前档（档位持久化在 PetitLua.cfg 的 preset=）
        static const char *kPresetName[3] = {"省电档##l_eco", "默认档##l_def", "全开档##l_max"};
        static const char *kPresetTip[3] = {
                "人物 80ms / 其它 200ms：弱机、长时间挂机用",
                "人物 40ms / 其它 100~120ms：与 PC 默认一致",
                "人物 30ms / 其它 60~100ms：强机专用，弱机会自动降频"};
        for (int pi = 0; pi < 3; pi++) {
            if (pi) ImGui::SameLine();
            const bool cur = (g_s.luaPreset == pi);
            if (cur) ImGui::PushStyleColor(ImGuiCol_Button,
                                           ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f));
            if (ImGui::Button(kPresetName[pi], U(96, 34))) {
                g_s.luaPreset = pi;
                write_lua_cfg_preset(pi);
                luahost::Reload();
            }
            if (cur) ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", kPresetTip[pi]);
        }
    }
        if (ImGui::Button("自动选档##l_auto", U(120, 34))) {
            const int cores = cpu_cores();
            const double peak = perf_batch_peak_ms();
            int pick = 0;
            if (peak >= 12.0) pick = 1;                       // 之前就卡过 -> 省电
            else if (peak >= 0.0 && peak <= 4.0 && cores >= 8) pick = 2;  // 富余 -> 全开
            else if (cores > 0 && cores <= 4) pick = 1;        // 小核机 -> 省电
            g_s.luaPreset = pick;
            write_lua_cfg_preset(pick);
            luahost::Reload();
            petit::Log("[Panel] 自动选档 -> 预设=%d（cores=%d peak=%.1fms）", pick, cores, peak);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("按 CPU 核数 + 上次 batch peak 推荐：卡过->省电，核多且富余->全开");

    ImGui::Separator();
    // ---- 新增脚本（PC 2026-12 版迁移）：自动进食 / 聊天完整显示 ----
    ImGui::TextColored(ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f), "新功能（PC v6.11 迁移）");
    {
        static bool eatOn = false, chatOn = false, chatReplace = true;
        static bool inited = false;
        if (!inited) {
            inited = true;
            kv_bool("PetitEatCmd.txt", "enabled", eatOn);
            kv_bool("PetitChatFullCmd.txt", "enabled", chatOn);
            kv_bool("PetitChatFullCmd.txt", "replace", chatReplace);
        }
        if (ImGui::Button("→ 自动吃食物在「时间」页##eat_go", U(260, 34))) g_s.selTab = 1;
        ImGui::SameLine();
        ImGui::Checkbox("聊天完整显示##chat_en", &chatOn);
        ImGui::SameLine();
        if (ImGui::Checkbox("替换截断气泡##chat_rp", &chatReplace)) {
            FILE *f = petit::OpenWrite("PetitChatFullCmd.txt");
            if (f) {
                fprintf(f, "enabled=%d\nreplace=%d\n", chatOn ? 1 : 0, chatReplace ? 1 : 0);
                fclose(f);
                petit::CommitWrite("PetitChatFullCmd.txt");
            }
        }
        ImGui::TextDisabled("自动吃食物已移到「时间」页（含体力回显/阈值/测试按钮）；本页只剩聊天完整显示");
    }

    ImGui::Separator();
    // ---- 一键总开关（PC「杂项」页的 全部启用 / 全部关闭 / 刷新）----
    ImGui::TextColored(ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f), "一键总开关");
    {
        auto write_all = [](bool on) {
            g_s.collectEnabled = on;
            g_s.fishEnabled = on;
            g_s.bugEnabled = on;
            g_s.catchEnabled = on;
            g_s.eatEnabled = on;
            g_s.skipEnabled = on;
            g_s.charEnabled = on;
            g_s.cwEnabled = on;
            write_collect_cmd();
            write_fish_cmd();
            write_bug_cmd();
            write_eat_cmd();
            write_skip_cmd();
            write_char_cmd();
            write_chatwatch_cmd();
            petit::Log("[Panel] 一键%s全部功能", on ? "启用" : "关闭");
        };
        if (ImGui::Button("全部启用##all_on", U(120, 34))) write_all(true);
        ImGui::SameLine();
        if (ImGui::Button("全部关闭##all_off", U(120, 34))) write_all(false);
        ImGui::SameLine();
        if (ImGui::Button("恢复模块链##all_reload", U(150, 34))) {
            luahost::Reload();
            petit::Log("[Panel] 恢复模块链（重载脚本）");
        }
        ImGui::SameLine();
        if (ImGui::Button("刷新##all_refresh", U(96, 34))) {
            load_collect_status();
            load_fish_status();
            load_bug_status();
            load_char_status();
            load_eat_status();
            load_chatwatch_status();
            load_perf_probe();
        }
        ImGui::TextDisabled("全部启用 = 把采集/钓鱼/捕虫/赶海/吃食物/跳过/人物/聊天监听一起打开");
    }

    ImGui::Separator();
    // ---- 对话 / 过场跳过（PetitSkipTalk.lua，PC v1.0）----
    ImGui::TextColored(ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f), "对话 / 过场跳过");
    {
        if (ImGui::Checkbox("启用跳过##sk_en", &g_s.skipEnabled)) write_skip_cmd();
        ImGui::SameLine();
        static bool skInited = false;
        if (!skInited) { skInited = true; }
        int mode = g_s.skipMode;
        ImGui::SetNextItemWidth(U(200, 0).x);
        if (ImGui::Combo("模式##sk_mode", &mode, "逐页推进\0整段结束\0")) {
            g_s.skipMode = mode;
            write_skip_cmd();
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("跳过过场动画##sk_cut", &g_s.skipCutscene)) write_skip_cmd();
        // ---- PC「跳过对话设置」折叠区同款选项 ----
        if (ImGui::TreeNode("跳过对话设置##sk_set")) {
            if (ImGui::Checkbox("自动选选项##sk_choice", &g_s.skipChoice)) write_skip_cmd();
            ImGui::SameLine();
            ImGui::SetNextItemWidth(U(120, 0).x);
            if (ImGui::InputInt("选第几个##sk_pick", &g_s.skipChoicePick, 1, 1)) {
                if (g_s.skipChoicePick < 1) g_s.skipChoicePick = 1;
                if (g_s.skipChoicePick > 9) g_s.skipChoicePick = 9;
                write_skip_cmd();
            }
            if (ImGui::Checkbox("只跳有说话人的##sk_speaker", &g_s.skipRequireSpeaker)) write_skip_cmd();
            ImGui::SameLine();
            if (ImGui::Checkbox("仅游戏在前台时##sk_focus", &g_s.skipOnlyFocused)) write_skip_cmd();
            ImGui::SetNextItemWidth(U(230, 0).x);
            if (ImGui::SliderInt("翻页间隔(ms)##sk_adv", &g_s.skipAdvanceMs, 60, 800)) write_skip_cmd();
            ImGui::SameLine();
            ImGui::SetNextItemWidth(U(200, 0).x);
            if (ImGui::SliderFloat("过场倍速##sk_spd", &g_s.skipCutsceneSpeed, 1.0f, 8.0f, "%.1fx")) write_skip_cmd();
            ImGui::TreePop();
        }
        ImGui::TextDisabled("「逐页推进」看得见文本；「整段结束」最快但直接跳过剧情");
    }

    ImGui::Separator();
    // ---- 陌生人聊天旁路（PetitChatWatch.lua）----
    ImGui::TextColored(ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f), "查看陌生人聊天");
    {
        if (ImGui::Checkbox("启用监听##cw_en", &g_s.cwEnabled)) write_chatwatch_cmd();
        ImGui::SameLine();
        if (ImGui::Checkbox("只看陌生人##cw_str", &g_s.cwOnlyStranger)) write_chatwatch_cmd();
        ImGui::SameLine();
        if (ImGui::Checkbox("深度扫描##cw_deep", &g_s.cwDeep)) write_chatwatch_cmd();
        ImGui::SameLine();
        if (ImGui::Checkbox("气泡钩子##cw_hook", &g_s.cwHook)) {
            FILE *f2 = petit::OpenWrite("PetitChatHook.cfg");
            if (f2) {
                fprintf(f2, "# 1 = 开 IL2CPP set_text 钩子（兜底用；set_text 很热，平时保持 0）\n");
                fprintf(f2, "enabled=%d\n", g_s.cwHook ? 1 : 0);
                fclose(f2);
                petit::CommitWrite("PetitChatHook.cfg");
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("清空日志##cw_clr", U(120, 34))) write_chatwatch_cmd(true);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(U(150, 0).x);
        if (ImGui::SliderInt("保留行##cw_keep", &g_s.cwKeep, 20, 1000)) write_chatwatch_cmd();
        ImGui::Text("运行 %s · 累计 %d 条 · 陌生人 %d 条", g_s.cwRunning ? "中" : "停止",
                    g_s.cwTotal, g_s.cwStranger);
        {
            char st[128] = {0};
            if (petit::ReadKV("PetitChatHookStatus.txt", "stage", st, sizeof(st))) {
                char hooked[16] = {0};
                petit::ReadKV("PetitChatHookStatus.txt", "hooked", hooked, sizeof(hooked));
                ImGui::TextDisabled("气泡钩子：%s（hooked=%s）", st, hooked[0] ? hooked : "0");
            }
        }
        if (ImGui::BeginChild("##cw_log", ImVec2(0, U(180, 0).y), true)) {
            ImGui::TextUnformatted(g_s.cwLog.empty()
                                   ? "（还没有抓到消息；进世界后别人说话才会出现）"
                                   : g_s.cwLog.c_str());
        }
        ImGui::EndChild();
    }

    ImGui::Separator();
    // ---- 性能探针（脚本批处理耗时 + 每个脚本 last/peak/avg/gated）----
    if (ImGui::TreeNode("性能探针（卡就发这个给我）##perf")) {
        ImGui::TextDisabled("batch=本拍所有脚本总耗时；gated>0 且 runs=0 表示未授权被拦");
        if (ImGui::BeginChild("##perf_body", ImVec2(0, U(200, 0).y), true)) {
            ImGui::TextUnformatted(g_s.perfText.empty() ? "（还没生成；脚本跑起来后约 18 秒出现）"
                                                       : g_s.perfText.c_str());
        }
        ImGui::EndChild();
        if (ImGui::Button("刷新##perf_re", U(110, 34))) load_perf_probe();
        ImGui::SameLine();
        if (ImGui::Button("写出默认配置##perf_dump", U(190, 34))) {
            write_collect_cmd(); write_bug_cmd(); write_fish_cmd(); write_char_cmd();
            write_lua_cfg(); write_skip_cmd(); write_chatwatch_cmd();
            petit::Log("[Panel] 已写出全部默认配置");
        }
        ImGui::TreePop();
    }

    ImGui::Separator();
    // ---- 工作目录 / 诊断 ----
    ImGui::TextColored(ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f), "工作目录");
    ImGui::TextWrapped("%s", petit::Dir());
    ImGui::TextDisabled("面板/脚本/日志都在这；同名 .lua 放进这里会覆盖内嵌版本");
    if (ImGui::Button("写全部默认配置##m_dump", U(200, 34))) {
        write_collect_cmd();
        write_bug_cmd();
        write_fish_cmd();
        write_char_cmd();
        write_lua_cfg();
        petit::Log("[Panel] 已写出全部默认配置");
    }
    ImGui::Separator();
    ImGui::TextDisabled("PC 端热键（F1~F12/Insert）在安卓上没有物理键盘，");
    ImGui::TextDisabled("对应功能改到各页签的开关上；面板隐藏请点右上角 × 。");
}

// ============================================================================
//  主窗口
// ============================================================================
void draw_window() {
    ImGuiIO &io = ImGui::GetIO();
    float S = io.DisplaySize.y / 1080.0f;
    if (S < 0.6f) S = 0.6f;
    if (S > 1.6f) S = 1.6f;

    StyleGuard sg(S);

    if (!g_visible) {
        // ---- 收起态的「菜单」悬浮按钮（可拖动 + 位置记忆）----
        // 老实现踩了两个坑，合起来就是"缩小之后拖不动"：
        //   1) ImGuiWindowFlags_NoMove  —— 窗口被禁止移动，ImGui 压根不处理拖拽；
        //   2) ImGuiCond_Always 每帧 SetNextWindowPos —— 就算能拖，下一帧也被拉回右上角。
        // 现在：
        //   · 去掉 NoMove，位置由我们自己记账（s_fabPos）；
        //   · 只在"鼠标空闲"的帧才把窗口摆回记账位置 —— 按住拖动的那几帧完全不干预，
        //     ImGui 就能正常把窗口拖着走；
        //   · 拖完写进 PetitUI.cfg，下次进游戏还在原地；
        //   · 触摸命中区域从"只有按钮"扩到"整个窗口"，按在窗口边缘也能拖。
        static ImVec2 s_fabPos(0, 0);
        static bool s_fabPosLoaded = false;
        static bool s_mouseWasBusy = false;

        if (!s_fabPosLoaded) {
            s_fabPosLoaded = true;
            float fx = -1.0f, fy = -1.0f;
            petit::ReadFloat("PetitUI.cfg", "fab_x", fx);
            petit::ReadFloat("PetitUI.cfg", "fab_y", fy);
            if (fx >= 0.0f && fy >= 0.0f) {
                s_fabPos = ImVec2(fx, fy);
            } else {
                s_fabPos = ImVec2(io.DisplaySize.x - 215 * S, 26 * S);   // 默认右上角
            }
        }

        // 夹回屏幕内：拖丢到屏幕外就再也摸不到了
        const float kFabW = 160 * S + 20, kFabH = 62 * S + 20;
        if (s_fabPos.x < 0) s_fabPos.x = 0;
        if (s_fabPos.y < 0) s_fabPos.y = 0;
        if (s_fabPos.x > io.DisplaySize.x - kFabW) s_fabPos.x = io.DisplaySize.x - kFabW;
        if (s_fabPos.y > io.DisplaySize.y - kFabH) s_fabPos.y = io.DisplaySize.y - kFabH;

        const bool mouseBusy = ImGui::IsMouseDown(0);
        if (!mouseBusy) {
            // 空闲帧：把窗口摆回记账位置（窗口被 ImGui 回收重建后也能复位）
            ImGui::SetNextWindowPos(s_fabPos, ImGuiCond_Always);
        }
        // 拖动结束（上一帧还按着、这一帧松了）-> 落盘，别每帧写文件
        if (s_mouseWasBusy && !mouseBusy) {
            FILE *f = petit::OpenWrite("PetitUI.cfg");
            if (f) {
                fprintf(f, "fab_x=%.0f\nfab_y=%.0f\n", (double) s_fabPos.x, (double) s_fabPos.y);
                fclose(f);
                petit::CommitWrite("PetitUI.cfg");
            }
        }
        s_mouseWasBusy = mouseBusy;

        const bool fabOpen = ImGui::Begin("##petit_fab", nullptr,
                                          ImGuiWindowFlags_NoTitleBar |
                                          ImGuiWindowFlags_NoResize |
                                          ImGuiWindowFlags_AlwaysAutoResize |
                                          ImGuiWindowFlags_NoSavedSettings);
        if (fabOpen) {
            if (ImGui::Button("菜单##fab", ImVec2(160 * S, 62 * S))) g_visible = true;

            const ImVec2 wp = ImGui::GetWindowPos();
            const ImVec2 ws = ImGui::GetWindowSize();
            // 拖动中：ImGui 会改窗口位置，这里把新位置记进 s_fabPos，
            // 这样松手后的空闲帧"摆回记账位置"就是同一个点，不会弹回原处。
            if (mouseBusy) s_fabPos = wp;

            // 命中区域 = 整个窗口（不是只有按钮）：按在按钮外面的内边距上也能拖
            g_fabX0 = wp.x;
            g_fabY0 = wp.y;
            g_fabX1 = wp.x + ws.x;
            g_fabY1 = wp.y + ws.y;
        }
        ImGui::End();
        // 收起态也算「ImGui 活着」：右上角小按钮能不能点，全靠这个心跳放行触摸
        g_lastDrawMs = mono_ms();
        g_drawFrames.fetch_add(1);
        return;
    }

    // 窗口同步放大：字号 26 之后 8 个页签要 8x94px 才排得开，
    // 560 宽会把「卡密/赶海」这类两字页签挤到换行裁字。
    ImGui::SetNextWindowPos(ImVec2(28 * S, 70 * S), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(880 * S, 930 * S), ImGuiCond_FirstUseEver);
    bool open = g_visible.load();
    if (ImGui::Begin("星布谷地 · 安卓全功能", &open,
                     ImGuiWindowFlags_NoCollapse)) {
        ImGui::TextDisabled("%s", version_text().c_str());
        // ---- 顶部卡顿告警条（batch peak 超阈值才出现，省电档/降频后就消失）----
        {
            static long long lastWarnMs = 0;
            static unsigned peakShownMs = 0;
            const long long nowMs = mono_ms();
            if (nowMs - lastWarnMs > 3000) {
                lastWarnMs = nowMs;
                // perfText 形如 "...batch last=0.20ms peak=12.30ms..."
                const size_t p = g_s.perfText.find("peak=");
                if (p != std::string::npos) {
                    const double v = strtod(g_s.perfText.c_str() + p + 5, nullptr);
                    peakShownMs = (unsigned) v;
                }
            }
            if (peakShownMs >= 12 || peakShownMs >= 6) {
                char worst[64] = {0};
                double worstMs = 0.0;
                const bool hasWorst = perf_worst_script(worst, sizeof(worst), &worstMs);
                if (peakShownMs >= 12) {
                    ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.30f, 1.0f),
                                       "⚠ 脚本单拍峰值 %u ms%s%s —— 去「杂项 → 省电档」",
                                       peakShownMs,
                                       hasWorst && worstMs >= 6.0 ? "（最慢：" : "",
                                       hasWorst && worstMs >= 6.0 ? worst : "");
                } else {
                    ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.25f, 1.0f),
                                       "脚本单拍峰值 %u ms%s%s（偏高，注意）", peakShownMs,
                                       hasWorst && worstMs >= 6.0 ? "（最慢：" : "",
                                       hasWorst && worstMs >= 6.0 ? worst : "");
                }
            }
        }
        ImGui::Separator();

        // 页签用手动按钮而不是 ImGui TabBar：
        //   1) 触屏下按钮更大更好点；
        //   2) TabBar 在窗口宽度不足时会出现滚动/挤压，真机上出现过「默认停在
        //      赶海页、点别的页签没反应」的现象，手动状态机最省心。
        static const char *kTabNames[8] = {"卡密", "时间", "采集", "钓鱼",
                                           "赶海", "捕虫", "人物", "杂项"};
        const float btnW = (ImGui::GetContentRegionAvail().x - 7 * 10 * S) / 8.0f;
        for (int i = 0; i < 8; i++) {
            if (i) ImGui::SameLine(0, 10 * S);
            const bool cur = (g_s.selTab == i);
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  cur ? ImVec4(158 / 255.f, 104 / 255.f, 48 / 255.f, 1.0f)
                                      : ImVec4(226 / 255.f, 214 / 255.f, 192 / 255.f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  cur ? ImVec4(1, 1, 1, 1)
                                      : ImVec4(58 / 255.f, 58 / 255.f, 56 / 255.f, 1.0f));
            char label[32];
            snprintf(label, sizeof(label), "%s##tab%d", kTabNames[i], i);
            if (ImGui::Button(label, ImVec2(btnW, 64 * S))) g_s.selTab = i;
            ImGui::PopStyleColor(2);
        }
        ImGui::Separator();

        // ---- 写死的功能门槛：每个功能页都必须先过服务器下发的功能位 ----
        //  没登录 / 功能位没下发 → 页面只画红字，控件根本不渲染，点不到也执行不了。
        switch (g_s.selTab) {
            case 0:
                tab_license();
                break;
            case 1:
                if (require_feature("xb.time", "时间加速")) tab_time();
                break;
            case 2:
                // PC 同款：采集页要同时有 collect + shake 两个功能位
                if (require_feature("xb.collect", "自动采集")) {
                    if (require_feature("xb.shake", "摇树/李子")) tab_collect();
                }
                break;
            case 3:
                if (require_feature("xb.fish", "钓鱼")) tab_fish();
                break;
            case 4:
                if (require_feature("xb.seahunt", "自动赶海")) tab_seahunt();
                break;
            case 5:
                if (require_feature("xb.bugcatch", "自动捕虫")) tab_bug();
                break;
            case 6:
                if (require_feature("xb.char", "人物功能")) tab_char();
                break;
            case 7:
                if (require_feature("xb.guard", "过检测/杂项")) tab_misc();
                break;
            default:
                g_s.selTab = 0;
                break;
        }
        // 记录窗口矩形：Java 触控层据此判断「这次触摸是给面板还是给游戏」
        {
            ImVec2 p = ImGui::GetWindowPos();
            const ImVec2 s = ImGui::GetWindowSize();
            // 顺手把窗口夹回屏幕内：面板可以被拖动，但拖出边界就再也摸不到了
            // （ImGui 默认不限制窗口位置，玩家把标题栏拖到屏幕外 = 面板永久丢失）
            const float margin = 70 * S;
            float nx = p.x, ny = p.y;
            if (nx > io.DisplaySize.x - margin) nx = io.DisplaySize.x - margin;
            if (ny > io.DisplaySize.y - margin) ny = io.DisplaySize.y - margin;
            if (nx + s.x < margin) nx = margin - s.x;
            if (ny + s.y < margin) ny = margin - s.y;
            if (nx != p.x || ny != p.y) {
                ImGui::SetWindowPos(ImVec2(nx, ny));
                p = ImVec2(nx, ny);
            }
            g_winX = p.x;
            g_winY = p.y;
            g_winW = s.x;
            g_winH = s.y;
        }
    }
    ImGui::End();
    g_visible = open;
    // 渲染心跳：WantsTouch 只在这之后才敢吞触摸
    g_lastDrawMs = mono_ms();
    g_drawFrames.fetch_add(1);
}

} // namespace

// ============================================================================
//  对外接口
// ============================================================================
void Install() {
    bool expected = false;
    if (!g_installed.compare_exchange_strong(expected, true)) return;

    petit::InitDir();
    // zygisk 会在 Application 初始化前就 dlopen 本库，那时 /sdcard 可能还没挂载，
    // 所以先自检一次：不可写就自动切到游戏内部私有目录，再往下写配置文件。
    petit::SelfTest("panel-init");
    petit::Log("[Panel] 启动：工作目录 %s", petit::Dir());
    // 状态对象是「函数内静态」，到这里一定已按成员默认值构造完毕（见 PanelStateRef 注释）

    // 首次启动写一份默认配置（不覆盖已有文件），方便用户/脚本直接读
    if (!petit::FileExists("PetitCmd.txt")) write_collect_cmd();
    if (!petit::FileExists("PetitBugCmd.txt")) write_bug_cmd();
    if (!petit::FileExists("PetitFishCmd.txt")) write_fish_cmd();
    if (!petit::FileExists("PetitCharCmd.txt")) write_char_cmd();
    {
        // 预设：有 preset= 就用用户的；第一次（老配置/新装）按设备自动选一次再落盘。
        // 判据：上次 batch peak（>12ms 说明扛不住 -> 省电）+ CPU 核数（<=4 核 -> 省电）。
        char pbuf[16] = {0};
        if (petit::ReadKV("PetitLua.cfg", "preset", pbuf, sizeof(pbuf))) {
            const int p = atoi(pbuf);
            g_s.luaPreset = (p >= 0 && p <= 2) ? p : 0;
        } else {
            const int cores = cpu_cores();
            const double peak = perf_batch_peak_ms();
            int pick = 0;
            if (peak >= 12.0) pick = 1;
            else if (cores > 0 && cores <= 4) pick = 1;
            else if (peak >= 0.0 && peak <= 4.0 && cores >= 8) pick = 0;   // 保持默认档
            g_s.luaPreset = pick;
            write_lua_cfg_preset(pick);
            petit::Log("[Panel] 首次自动选档 -> 预设=%d（cores=%d peak=%.1fms）", pick, cores, peak);
        }
    }

    // ---- 配置契约自愈（v2.1.1）----
    // 老版本面板写的 PetitCmd.txt / PetitFishCmd.txt 里没有 PC v15 / v6.11 脚本
    // 需要的键（radius_mode / anim_speed / item_flower / bite_ms …）。脚本读不到
    // 就用内置默认值，表现就是「面板上点了、游戏里没反应」。这里检测标记键，
    // 缺了就把四份 cmд 按新契约重写一次（用户自己改过的值会读回来再写，不会丢）。
    {
        char probe[64] = {0};
        const bool needCollect = !petit::ReadKV("PetitCmd.txt", "radius_mode", probe, sizeof(probe));
        const bool needFish    = !petit::ReadKV("PetitFishCmd.txt", "bite_ms", probe, sizeof(probe));
        const bool needEat     = !petit::ReadKV("PetitEatCmd.txt", "cooldown", probe, sizeof(probe));
        const bool needChar    = !petit::ReadKV("PetitCharCmd.txt", "zerog", probe, sizeof(probe));
        const bool needSkip    = !petit::ReadKV("PetitSkipCmd.txt", "cutscene_speed", probe, sizeof(probe));
        const bool needChatW   = !petit::ReadKV("PetitChatCmd.txt", "only_stranger", probe, sizeof(probe));
        if (needCollect) {
            load_collect_status();
            // 新契约字段的出厂默认（必须显式赋，否则可能带着 0 写出去）
            g_s.itemFlower = true;  g_s.itemCrop = true;
            g_s.itemPickupNew = true; g_s.itemAreapick = false;
            g_s.collectRadiusMode = false; g_s.collectRadius = 3.0f;
            g_s.collectAnimSpeed = 1.0f; g_s.collectAnimHoldMs = 200;
            g_s.collectTickMs = 60; g_s.tpDelayMs = 150; g_s.tpGapMs = 80;
            g_s.tpMulti = false; g_s.tpTries = 3;
            write_collect_cmd();
        }
        if (needFish) {
            load_fish_status();
            g_s.fishBiteMs = 260; g_s.fishCastHoldMs = 420; g_s.fishPullHoldMs = 320;
            g_s.fishQteMs = 180; g_s.fishSettleMs = 500; g_s.fishScanEvery = 2;
            g_s.fishMaxFish = 0;
            g_s.fishPinFace = true; g_s.fishWalkFace = true; g_s.fishAirStand = true;
            g_s.fishTakeout = false; g_s.fishTpToShore = false;
            write_fish_cmd();
        }
        if (needEat) {
            FILE *f = petit::OpenWrite("PetitEatCmd.txt");
            if (f) {
                fputs("enabled=0\nauto=1\nfood=0\nthreshold=60\ncount=1\ncooldown=2500\n", f);
                fclose(f);
                petit::CommitWrite("PetitEatCmd.txt");
            }
        }
        if (needChar) { write_char_cmd(); }
        if (needSkip) { write_skip_cmd(); }
        if (needChatW) { write_chatwatch_cmd(); }
        if (needCollect || needFish || needEat || needChar) {
            petit::Log("[Panel] 配置契约自愈：collect=%d fish=%d eat=%d char=%d skip=%d chat=%d",
                       needCollect ? 1 : 0, needFish ? 1 : 0, needEat ? 1 : 0, needChar ? 1 : 0,
                       needSkip ? 1 : 0, needChatW ? 1 : 0);
        }
    }

    petitauth::Install();
    // 过检测 / Lua 通道按安全模式决定装不装（崩溃自愈会逐级关掉）
    if (petitsafe::Guard()) {
        petitguard::Install();
    } else {
        petit::Log("[Safe] 已跳过过检测 hook（guard=0）");
    }
    if (petitsafe::Lua()) {
        luahost::Install();
    } else {
        petit::Log("[Safe] 已跳过 Lua 通道（lua=0）");
    }

    pthread_t th;
    if (pthread_create(&th, nullptr, sync_worker, nullptr) == 0) pthread_detach(th);
}

// ===========================================================================
//  授权熔断（PC 同款 enforce_auth）
//  每 200ms 检查一次：一旦从「已授权」变成「无效」（到期/被禁用/被吊销/
//  签名失败/硬 TTL 到期），立刻：
//    1) 时间加速回 1.0；2) 各功能总开关清零；3) 把 enabled=0 写进所有 cmd 文件
//    （只改面板变量没用，Lua 那边还在按旧 cmd 跑）；4) 关掉过检测；5) 切回卡密页。
//  注意：授权失效不上报篡改 —— 到期/断网/管理员禁用都不是「客户端被篡改」。
// ===========================================================================
void enforce_auth() {
    static int lastOk = -1;
    static long long lastMs = 0;
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long now = (long long) ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
    if (now - lastMs < 200) return;
    lastMs = now;

    petitauth::Watchdog();
    const int ok = petitauth::IsOk() ? 1 : 0;

    // 未授权时，时间加速 / 过检测一律不许处于开启状态
    // （不是等掉线才关，而是每次没授权就强制关 —— 防止有人直接改 cfg 文件绕过面板）
    if (!ok) {
        if (ta::GetStatus().enabled) {
            ta::SetEnabled(false);
            ta::PersistConfig();
        }
        if (petitguard::Snapshot().enabled) petitguard::SetEnabled(false);
    }

    if (lastOk == 1 && ok == 0) {
        petit::Log("[Panel] ======== AUTH LOST ======== 强制关闭全部功能");
        // 1) 时间加速关掉并落盘
        ta::SetEnabled(false);
        ta::PersistConfig();
        // 2) 面板上的总开关
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            g_s.collectEnabled = false;
            g_s.fishEnabled = false;
            g_s.bugEnabled = false;
            g_s.charEnabled = false;
            g_s.guardEnabled = false;
            g_s.fishRunning = false;
            g_s.bugRunning = false;
            g_s.charFlying = false;
        }
        // 3) 同步给 Lua（关键：只改内存不改文件，脚本还会按旧 cmd 跑）
        write_collect_cmd();
        write_fish_cmd();
        write_bug_cmd();
        write_char_cmd();
        // 4) 过检测也关（授权失效就不该继续享受保护）
        petitguard::SetEnabled(false);
        // 5) 强切卡密页
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            g_s.selTab = 0;
        }
        petit::Log("[Panel] 授权熔断完成（不报篡改，因为到期/断网不是篡改信号）");
    }
    lastOk = ok;
}

void Draw() {
    enforce_auth();
    draw_window();
}

// ---------------------------------------------------------------------------
//  触摸命中判定（Java 全屏 TouchPad 每次 onTouchEvent 都会问这里）
//
//  返回 true  = 这次触摸归面板，TouchPad 吞掉（游戏收不到）
//  返回 false = 放行给游戏自己的 SurfaceView
//
//  ★ 线上事故修复：旧实现在「面板可见但还没算出窗口矩形」时 return true（保守吞掉）。
//    而 ImGui 面板只有在 Vulkan 管线真被我们接管之后才会画出第一帧 —— 只要接管失败
//    （指针收养只换了 1 个指针就收工 / 游戏走 GLES / 初始化失败），g_winW/g_winH 就
//    永远是 0，于是整块屏幕的触摸被 100% 吃掉：玩家点不动游戏，屏幕上又看不到任何
//    面板 = 反馈里那句「既没有触摸也没 UI 悬浮」。
//    现在加一道存活门禁：ImGui 一帧都没画出来、或超过 3 秒没更新（渲染线程卡死 /
//    切后台回来没恢复），一律放行，绝不吞触摸。
// ---------------------------------------------------------------------------
bool WantsTouch(float x, float y) {
    const long long lastDraw = g_lastDrawMs.load();
    if (lastDraw <= 0) return false;                // ImGui 从未渲染过 -> 全放行
    if (mono_ms() - lastDraw > 3000) return false;  // 渲染心跳断了 3 秒以上 -> 全放行

    if (g_visible) {
        const float w = g_winW.load(), h = g_winH.load();
        const float px = g_winX.load(), py = g_winY.load();
        if (w > 1 && h > 1) return x >= px && x <= px + w && y >= py && y <= py + h;
        return false;   // 可见但本帧矩形还没算出来：放行（下一帧就有值）
    }
    // 收起状态：只吃右上角「菜单」小按钮（矩形在 draw_window 里记录）
    return x >= g_fabX0.load() && x <= g_fabX1.load() && y >= g_fabY0.load() && y <= g_fabY1.load();
}

// ImGui 面板是否活着（渲染心跳 3 秒内）。给 Java 触控层 / 面板自检用。
bool UiAlive() {
    const long long last = g_lastDrawMs.load();
    return last > 0 && (mono_ms() - last) < 3000;
}

// 累计渲染帧数（0 = Vulkan 通道一次都没接管上，排查就靠这个数）
long long DrawFrames() { return g_drawFrames.load(); }

// 面板「能否被用户看到/点到」：只有 ImGui 活着时才成立
bool UiReady() { return UiAlive(); }

bool Visible() { return g_visible.load(); }
void SetVisible(bool on) { g_visible = on; }
void Toggle() { g_visible = !g_visible.load(); }

} // namespace petitpanel
