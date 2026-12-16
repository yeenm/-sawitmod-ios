// ============================================================================
//  GotPatch.h — 只改目标模块自己的 GOT 槽（不动 .text，绕开代码完整性校验）
// ============================================================================
#pragma once

namespace gp {

// 把 image 模块里 symbol 的 GOT 槽改成 replacement。
// 返回该槽原来的函数指针（未加载/未找到返回 nullptr）。
void *Replace(const char *image, const char *symbol, void *replacement);

// image 模块是否已加载
bool Loaded(const char *image);

} // namespace gp