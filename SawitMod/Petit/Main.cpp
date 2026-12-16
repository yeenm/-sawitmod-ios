// ============================================================================
//  Main.cpp — 星布谷地 iOS 版入口（安卓 Main.cpp 的平台层移植）
// ----------------------------------------------------------------------------
//  安卓入口：JNI_OnLoad / __attribute__((constructor))，渲染是 VulkanUI 接管
//  游戏 Vulkan 交换链，触控/卡密输入在 Java PanelUI。
//  iOS 入口：__attribute__((constructor))（注入 dylib 的 dlopen 时机），
//  渲染是自建 UIWindow + GLES3 + CADisplayLink（PetitOverlay），
//  触控/卡密输入在 UIKit overlay / UIAlertController。
//
//  顺序保持与安卓一致：
//    InitDir -> SafeMode -> TimeAccel -> 面板(overlay) -> panelui -> PetitPanel
//    -> ChatHook（安全模式允许时）
// ============================================================================
#include <csignal>
#include <mutex>

#include "PetitVersion.h"
#include "PetitChatHook.h"
#include "PetitCommon.h"
#include "PetitOverlay.h"
#include "PetitPanel.h"
#include "PetitSafeMode.h"
#include "PanelUI.h"
#include "TimeAccel.h"

static void boot_all() {
    static std::once_flag once;
    std::call_once(once, [] {
        signal(SIGPIPE, SIG_IGN);
        petit::InitDir();
        petitsafe::Begin(petit::Dir());
        ta::Install();
        if (petitsafe::Vulkan()) {
            petitoverlay::Install();
        } else {
            petit::Log("[Safe] 已跳过面板（overlay=0）");
        }
        if (petitsafe::Panel()) panelui::Install();
        else petit::Log("[Safe] 已跳过面板平台层");
        // 与安卓一致：petitpanel::Install 内部会拉起 auth / guard / luahost
        petitpanel::Install();
        if (petitsafe::Lua()) chathook::Install();
    });
}

__attribute__((constructor)) static void lib_entry() {
    // 构造期主线程还没起 UIKit runloop，先写一行日志再走统一的 boot_all
    petit::Log("constructor  %s", PETIT_VERSION_STR);
    boot_all();
}
