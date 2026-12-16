// ============================================================================
//  PetitCommon.h — iOS 版 petit 公共层（移植自安卓 / PC 的 p_path/p_fopen/plog）
// ----------------------------------------------------------------------------
//  与安卓版保持**完全一致的文件名与键名**（PetitCmd.txt / Petit*.cfg /
//  Petit*Status.txt / Petit.log），这样安卓/PC 的 Lua 脚本与面板语义可以原样搬。
//
//  与安卓的差异只有「目录怎么来」：
//    安卓: PETIT_WORKDIR → /sdcard/Android/data/<pkg>/files/Petit → ...
//    iOS : PETIT_WORKDIR（绝对路径）→ <HOME>/Documents/Petit
//          → <HOME>/Library/Application Support/Petit → /tmp/Petit
//  解析出来的目录会 setenv("PETIT_WORKDIR")，Lua 里 os.getenv('PETIT_WORKDIR') 可取到。
// ============================================================================
#pragma once

#include <cstdio>
#include <cstdint>
#include <cstddef>
#include <string>

#include <pthread.h>
#include <time.h>

// 毫秒睡眠（内部正确拆分 tv_sec/tv_nsec，避免 tv_nsec 超 1e9 触发 EINVAL）。
static inline void nano_ms_sleep(long ms) {
    if (ms <= 0) return;
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000L * 1000L;
    nanosleep(&ts, nullptr);
}

// 给线程起名。iOS 的 pthread_setname_np 只接收一个参数（最多 63 字节）。
static inline void petit_name_thread(const char *nm) {
    if (!nm) return;
    char buf[64];
    snprintf(buf, sizeof(buf), "%s", nm);
    pthread_setname_np(buf);
}

namespace petit {

// ---- 目录 ----
// 解析工作目录（幂等）。返回带结尾 '/' 的绝对路径。
const char *InitDir();
const char *Dir();
// 拼 <dir><name>；返回线程局部缓冲，只在本次调用内有效。
const char *Path(const char *name);
FILE *Fopen(const char *name, const char *mode);

// ---- 日志 ----
// 同时进 stderr 与 <dir>Petit.log；单文件上限 2MB 后停止追加。
void Log(const char *fmt, ...);
FILE *LogFile();

// ---- 原子写（先写 .tmp 再 rename，避免游戏读到写了一半的文件）----
FILE *OpenWrite(const char *name);
void CommitWrite(const char *name);

// ---- 配置文件读（行内 k=v，忽略 # 注释）----
bool  ReadKV(const char *name, const char *key, char *out, size_t cap);
int   ReadInt(const char *name, const char *key, int def);
float ReadFloat(const char *name, const char *key, float def);
bool  FileExists(const char *name);

// 工作目录自检（写一个 .selftest 探针）。
void  SelfTest(const char *tag);

// ---- 字符串小工具 ----
std::string Trim(const std::string &s);
bool StartsWith(const char *s, const char *prefix);

// iOS 没有 ELF 的 GNU_PROPERTY_BTI，保留同名接口给 Guard/LuaHost 调用。
bool BtiEnforced();
bool ModuleHasBti(const void *addr);

} // namespace petit
