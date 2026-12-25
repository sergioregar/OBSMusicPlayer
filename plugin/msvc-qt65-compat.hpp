#pragma once

// MSVC 19.50+ (VS 2026) removed the deprecated stdext checked/unchecked array
// iterator helpers that Qt 6.5's qcompilerdetection.h still references.
// Qt 6.6+ maps both macros directly to the raw pointer (x); mirror that here.
#if defined(_MSC_VER) && _MSC_VER >= 1950
#include <cstddef>
namespace stdext {
template <typename T>
constexpr T *make_unchecked_array_iterator(T *p) noexcept
{
    return p;
}
template <typename T>
constexpr T *make_checked_array_iterator(T *p, std::size_t) noexcept
{
    return p;
}
} // namespace stdext
#endif
