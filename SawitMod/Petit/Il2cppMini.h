// ============================================================================
//  Il2cppMini.h — 安卓端极简 il2cpp 桥（不生成 dump，不做全量索引）
//
//  用途：PC 端的 Lua 脚本能力靠 xlua.dll 导出的 Lua C API。安卓上没有 xlua.dll，
//  Lua 可能被静态链进 libil2cpp.so（符号未必导出）。所以安卓这边准备两条路：
//
//    路 A（首选）：在已加载的模块里扫到 lua_* 符号 → 完全照 PC 的做法跑
//    路 B（回退）：符号扫不到时，用 il2cpp 反射找到 XLua.LuaEnv，
//                 hook 它的 Tick() 拿到 Lua 线程 + LuaEnv 实例，
//                 再用 LuaEnv.DoString() 执行同样的小段引导脚本
//
//  本文件只提供「按名字找类/方法/字段 + 调用」这一层，够 LuaHost 用。
//  等价于 PC 端 PetitLua.cpp 里 GetProcAddress 拿到的那些函数指针。
// ============================================================================
#pragma once

#include <cstdint>
#include <string>

namespace il2 {

// 解析 libil2cpp.so 并取到全部 il2cpp_* 导出（幂等，失败可重试）
bool Init();
bool Ready();

void Attach();   // 当前线程 attach 到 IL2CPP 域（invoke 前必须）
void Detach();

void *Image(const char *imageName);                                   // 精确名，如 "XLua"
void *ClassInImage(const char *imageName, const char *ns, const char *name);
// 不知道在哪个 assembly 时用：遍历全部 assembly 找 ns::name
void *ClassAnywhere(const char *ns, const char *name);
// 遍历全部 assembly 找一个类名（namespace 任意），命中后可选回填 namespace/image
void *ClassBySimpleName(const char *name, std::string *outNs, std::string *outImage);

void *Method(void *klass, const char *name, int argc);   // 返回 MethodInfo*
void *MethodPtr(void *methodInfo);                       // 返回编译后的函数地址
const char *MethodName(void *methodInfo);
std::string ClassName(void *klass);

void *Field(void *klass, const char *name);              // 返回 FieldInfo*
int   FieldOffset(void *field);
void *StaticFieldAddr(void *klass, const char *fieldName);   // static_fields + offset

// 调用；返回值是 Il2CppObject*（值类型会被装箱），异常指针写 exc（可为 nullptr）
void *RuntimeInvoke(void *methodInfo, void *obj, void **params, void **exc);
void *NewString(const char *utf8);
std::string StringOf(void *il2cppString);                // Il2CppString* -> UTF-8
void *NewObject(void *klass);

// 从 hook 里拿到的 `this` 指针取出某个字段的原始值（int/ptrsize）
uintptr_t ReadPtrField(void *obj, void *klass, const char *fieldName);
int64_t ReadIntField(void *obj, void *klass, const char *fieldName);

// 最近的错误/诊断
const char *LastError();
int  AssemblyCount();
} // namespace il2
