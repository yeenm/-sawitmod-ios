// ============================================================================
//  PanelUI.h — iOS 版面板平台层（替代 Android 的 Java 悬浮层 + JNI 桥）
// ----------------------------------------------------------------------------
//  Android 的 PanelUI 负责：Java 触摸层（TouchPad）、卡密输入对话框
//  （CardInput）、Java trust-all HTTPS（HttpPost）。iOS 版：
//    * 触摸层 -> App/OverlayWindow（UIKit 窗口 + CADisplayLink，见 PetitOverlay）
//    * 卡密输入 -> UIAlertController（同文案：星布谷地 · 卡密登录 / 登录 / 只保存 / 取消）
//    * HTTPS -> NSURLSession + trust-all（见 PetitHttp.mm）
// ============================================================================
#pragma once

#include <string>

namespace panelui {

void Install();
// 弹出「输入卡密」对话框（任意线程可调）
void ShowCardDialog();
// 卡密服务器 HTTPS POST（trust-all），返回 http 码与响应体
bool HttpPostJava(const char *url, const char *body, int *outCode, std::string *outResp);

} // namespace panelui
