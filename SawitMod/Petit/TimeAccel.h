// ============================================================================
//  TimeAccel.h — 星布谷地 (com.miHoYo.Planet) 安卓 时间加速
// ============================================================================
#pragma once

#include <cstdint>

namespace ta {

// 运行状态快照（给游戏内 UI 显示）
struct Status {
    bool     enabled;        // 加速开关
    float    speed;          // 倍率
    bool     wallClock;      // 是否加速墙钟
    bool     engineOnly;     // scope 是否为 engine/global
    bool     installed;      // GOT 补丁是否已打上
    uint64_t totalCalls;     // 被改写的时钟读取总数
    uint64_t engineCalls;    // libunity / libmain
    uint64_t managedCalls;   // libil2cpp / libmonosgen
    int      patchedModules; // 打好补丁的模块数
    double   observedRatio;  // 监控线程实测倍率
};

bool Install();

void SetEnabled(bool on);
void SetSpeed(float speed);
void SetWallClock(bool on);
void SetEngineOnly(bool on);

Status GetStatus();
void   PersistConfig();
const char *ConfigPath();
void   ReloadConfig();

} // namespace ta