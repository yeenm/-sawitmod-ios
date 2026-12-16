// ============================================================================
//  PetitPanel.h — 安卓端 ImGui 面板（8 个页签，PC 端 PetitPanel 的移植）
//
//  页签与 PC 一一对应：卡密 / 时间 / 采集 / 钓鱼 / 赶海 / 捕虫 / 人物 / 杂项。
//  UI 框架从 PC 的 ImGui+DX11 换成已有的 ImGui+Vulkan（VulkanUI.cpp 里画）。
//
//  与 PC 的差异（都是为了触屏）：
//    · 没有物理键盘：PC 的 F1~F12 热键换成页签里的开关；
//      「超人模式」的 WASD/空格/Ctrl 换成面板上的虚拟方向键（写 PetitCharKeys.txt）
//    · 没有 ImGui InputText 输入法：卡密码/坐标用「点一下弹 Java 输入框」太重，
//      这里卡密直接给「粘贴框」按钮 —— 读系统剪贴板；坐标用 +/- 微调 + 取当前坐标
//    · 鼠标操作改成单指拖拽窗口 / 点击控件（VulkanUI 已经把触摸喂给 ImGui）
// ============================================================================
#pragma once

namespace petitpanel {

void Install();          // 起状态同步线程（幂等）；同时拉起 auth / guard / luahost
void Draw();             // 由 VulkanUI 每帧调用（ImGui 帧内）
bool Visible();
void SetVisible(bool on);
void Toggle();

// 触摸命中判定（Java 触控层调用）：命中面板才吞触摸。
// 面板从没渲染过 / 渲染心跳超过 3 秒 = 一律返回 false（放行给游戏），
// 这是「没 UI 也没触摸」那个线上事故的修复点。
bool WantsTouch(float x, float y);

// ImGui 面板存活状态（渲染心跳 3 秒内 = alive）
bool      UiAlive();
bool      UiReady();
long long DrawFrames();   // 累计渲染帧数，0 = Vulkan 通道从未接管成功

} // namespace petitpanel
