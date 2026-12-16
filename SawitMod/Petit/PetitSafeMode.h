// ============================================================================
//  PetitSafeMode.h — 崩溃自愈 / 安全模式（多机型远程排障）
//
//  背景：同一个内置包在 Android 13 上正常，部分 Android 15/16 新机
//        （vivo V2502A、Redmi Note 14 Pro+ …）一进游戏就闪退。
//        我们拿不到对方机器的 logcat，所以让程序自己「记住上次怎么死的」：
//
//  机制：
//    1) 启动时写 PetitRun.marker（count = 上次连续崩溃次数 + 1）；
//    2) 起一个 8 秒后的清理线程：能活过 8 秒 = 启动成功，把 count 清 0；
//    3) 下次启动如果发现 count>0（说明上次 8 秒内就死了），按阶梯逐级关：
//         count>=1 → 关过检测 hook（最可疑：inline hook 撞厂商 so）
//         count>=2 → 关 Vulkan 面板（显卡驱动/交换环）
//         count>=3 → 关 Lua 通道
//         count>=4 → 只保留「加载 + 写日志」，什么都不装
//    4) 每一步都写进 Petit.log，用户把日志发回来就能知道哪一层崩的。
//
//  也可以用 PetitSafe.cfg 手动指定（vulkan/guard/lua/panel = 0/1）。
// ============================================================================
#pragma once

namespace petitsafe {

// 上次启动是否 8 秒内崩过（>0 表示连续崩溃次数）
int CrashCount();

// 上次启动有没有真的留下崩溃现场（PetitCrash.txt）。
// 比 CrashCount 可靠：marker 存活 8 秒就清零，而 inline hook / ImGui 初始化
// 往往发生在"进场景之后"（>10 秒）—— 那种崩溃 CrashCount 永远是 0，
// 结果就是"崩一次 -> 清零 -> 下次照样崩"的死循环。这个标记只在崩溃时写、
// 启动时读一次就删，专门用来让 inline hook 在崩过之后自动降级。
bool LastCrashed();

// 各子系统是否启用（已把 PetitSafe.cfg 与崩溃阶梯合并后的结果）
bool Guard();
bool Vulkan();
bool Lua();
bool Panel();

// 启动时调用一次：读配置 + 计算阶梯 + 写 marker + 起成功判定线程
void Begin(const char *workDir);

} // namespace petitsafe
