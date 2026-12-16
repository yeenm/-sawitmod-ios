// ============================================================================
//  LuaHost.h — 安卓端 XLua 注入通道（PC 端 PetitLua.dll 的等价物）
//
//  PC 的做法（见 petit/all/PetitLua.cpp）：
//    xlua.dll 导出完整 Lua C API → MinHook 挂 lua_gettop → 首次命中拿到 lua_State
//    → 在该（Lua）线程里按脚本各自的间隔 luaL_loadstring + lua_pcallk
//
//  安卓没有 xlua.dll，所以这里做两条路，优先 A：
//
//    路 A  符号直连：遍历已加载 so 的 .dynsym 找 lua_gettop/lua_pcallk/...，
//          找到就完全照 PC 的做法（inline hook lua_gettop，注册表缓存编译结果）
//    路 B  il2cpp 反射：符号找不到时，用 il2cpp 找 XLua.LuaEnv，
//          hook 它的 Tick()（每帧被 LuaEnv.Update 调，天然是 Lua 线程），
//          首次命中拿到 LuaEnv 实例，之后用 LuaEnv.DoString() 逐脚本执行：
//          首次 DoString 把脚本编译进 _G.__petit_registry，之后每 tick 只
//          DoString 一行 "__petit_registry['x']()"
//
//  两条路共用同一套调度器：每脚本独立间隔、到期位图、编译缓存、错误回溯、
//  慢脚本诊断，以及和面板之间的文件 IPC（PetitLua.cfg / PetitLuaStatus.txt）。
// ============================================================================
#pragma once

#include <cstdint>

namespace luahost {

// 起后台线程：等进程里出现 Lua 环境 → 解析符号/类 → 装 hook → 开始调度
void Install();

bool Ready();                 // 已捕获 Lua 环境
uint64_t State();             // lua_State*（路 B 时为 rawL 字段里的值，可能为 0）
const char *Stage();          // 等待/就绪/失败的当前阶段（面板显示）
const char *ModeText();       // "lua-symbol" / "il2cpp-dostring" / "-"
int  ScriptCount();
int  RunCount();              // 脚本执行次数合计
void Reload();                // 清编译缓存 + 立刻重跑（面板「重载脚本」）
void SetEnabled(bool on);     // 停止/恢复自动 tick
bool Enabled();

} // namespace luahost
