// ============================================================================
//  PetitOverlay.h — iOS 悬浮菜单窗口（UIKit + CAEAGLLayer + ImGui GLES3）
// ----------------------------------------------------------------------------
//  安卓版把 ImGui 画在游戏的 Vulkan 交换链上（VulkanUI）。iOS 侧载没有
//  可写代码页 / 不适合 inline hook 游戏的渲染管线，沿用项目现有的做法：
//  自建透明 UIWindow + EAGLContext + CADisplayLink，独立画 ImGui，
//  菜单外触摸通过 hitTest 返回 nil 穿透给游戏。
// ============================================================================
#pragma once

namespace petitoverlay {

// 主线程调度（内部会重试等待 windowScene 就绪）
void Install();
bool IsRunning();
float WidthPx();
float HeightPx();

} // namespace petitoverlay
