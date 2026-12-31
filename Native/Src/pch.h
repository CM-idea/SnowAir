#pragma once
#include <include/Ling.h>
#include <windows.h>
#include <shellapi.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include "TextFmt.h"
#include "FeatureDemoBridge.h"
#include <cstdint>

// 类型分派：本工程以 /GR- 编译（无 RTTI），dynamic_cast 不可用。
// 约定：每个可被转换的类型定义 `static constexpr uint64_t kTag`，并 override
// `typeMask()` 把自己的位与基类掩码相或 —— 于是 `castAs<T>` 的语义与 RTTI 的
// dynamic_cast 一致（含子类：子类的掩码里带着父类的位）。
template <class T, class U>
inline T* castAs(U* p) noexcept
{
	return (p && (p->typeMask() & T::kTag) != 0) ? static_cast<T*>(p) : nullptr;
}
