// ============================================================================
//  PetitChatHook.h — 安卓版聊天钩子（对应 PC 的 PetitChatHook.cpp）
//
//  PC 做法：MinHook 钩 UnityEngine.UI.Text::set_text / TMPro set_text，
//           气泡消息最终一定要经过 setter，所以只要能显示就能截到。
//  安卓做法：同一套思路，但用 Dobby + Il2cppMini 解析方法地址（我们本来就有）。
//
//  风险与取舍：set_text 是**极热**函数（UI 每帧刷新大量文本），
//  所以这里默认**关闭**，由 PetitChatHook.cfg 的 enabled=1 显式开启；
//  开启后也只做「限长 + 去重 + 黑名单」的极轻量过滤，
//  绝大多数调用于是只花一次长度判断（读 Il2CppString.length，不转 UTF-8）。
//
//  IPC：<workdir>PetitChatLog.txt  追加 `[HH:MM:SS] #hook  hook: text`
//       <workdir>PetitChatHookStatus.txt  installed / hooked / calls / kept
// ============================================================================
#pragma once

namespace chathook {

void Install();          // 起工作线程：等 il2cpp 就绪 -> 解析方法 -> DobbyHook
bool Hooked();           // 是否已挂上
unsigned long long Calls();      // set_text 调用次数（含被过滤的）
unsigned long long Kept();       // 实际记录下来的条数
const char *Stage();

} // namespace chathook
