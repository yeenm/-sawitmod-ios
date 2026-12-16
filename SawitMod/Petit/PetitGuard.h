// ============================================================================
//  PetitGuard.h — 安卓端「过检测 / 反上报」（PC 端 PetitGuard 的等价实现）
//
//  PC 端拦的是 Windows 那一套：mhypbase/projectpbase（LIEF 模块表 + 验签）、
//  Astrolabe APM、telemetry、SDK 上传器、WinHTTP/WinINet、裸 socket、
//  MiniDumpWriteDump、崩溃子进程、事件日志。
//
//  安卓上等价的面（同一个米哈游 SDK 体系的移动作法）：
//    · 扫 /proc/self/maps 找可疑模块            → hook open/openat 过滤 maps 内容
//    · 扫 root/zygisk/frida/xposed 痕迹          → hook open/openat/access/stat 挡路径
//    · 扫外部存储里我们的工作目录（脚本/日志）    → 同上，挡工作目录
//    · APM/日志上报（域名解析在明文里）           → hook getaddrinfo 命中即失败
//    · 反调试（ptrace 附加）                      → hook ptrace 拒绝 ATTACH/SEIZE
//
//  与 PC 的接口/文件保持同名：
//    面板 → guard : PetitGuardCmd.txt      (enabled / hide_modules / report_block /
//                                           hide_root / anti_debug / hosts)
//    guard → 面板 : PetitGuardStatus.txt   (installed / enabled / hooks / hidden /
//                                           blocked / last / msg)
// ============================================================================
#pragma once

namespace petitguard {

struct Status {
    int installed;
    int enabled;
    int hooks;                 // 已挂钩子数
    int hidden;                // 当前被隐藏的模块数（maps 里出现我们的库时计 1）
    unsigned blocked;          // 累计拦截次数
    unsigned sockBlocked;      // 上报域名拦截
    unsigned fileBlocked;      // 敏感路径拦截
    unsigned mapsFiltered;     // maps 过滤次数
    unsigned ptraceBlocked;    // 反调试拦截
    char last[128];
    char msg[128];
};

void Install();                     // 幂等：挂全部 hook + 起轮询线程
void Tick();                        // 每 200ms 由自己线程调用：读 cmd / 写 status
void SetEnabled(bool on);
bool Enabled();
Status Snapshot();
const char *WorkDir();

} // namespace petitguard
