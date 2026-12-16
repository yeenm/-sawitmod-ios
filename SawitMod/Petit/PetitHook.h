// ============================================================================
//  PetitHook.h — inline hook 统一入口（越狱/TrollStore 可用，侧载优雅降级）
// ----------------------------------------------------------------------------
//  Android 版所有 LuaHost / Guard / ChatHook 都直接用 DobbyHook。iOS 侧载
//  没有可写代码页（没有 JIT 权限），Dobby 写代码页会失败甚至把游戏打坏，
//  所以这里在真正调用 DobbyHook 之前做一次运行时能力探测：
//    * 只有进程拿得到 RWX 可执行内存（越狱/TrollStore/JIT）才允许 inline hook
//    * 探测不到就一律返回失败（调用方走原来的「等 5 秒重试」/「hook 失败」分支）
//    * 可用环境变量 PETIT_ALLOW_HOOK=1 强制放行、=0 强制禁用（排障用）
// ============================================================================
#pragma once

namespace petithook {

bool Available();
int Hook(void *address, void *replace_func, void **origin_func);

} // namespace petithook
