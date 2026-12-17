#pragma once
#include <cstdint>
namespace rex::memory {
using fourcc_t = uint32_t;
constexpr inline fourcc_t make_fourcc(char a, char b, char c, char d) { return fourcc_t((fourcc_t(a) << 24) | (fourcc_t(b) << 16) | (fourcc_t(c) << 8) | fourcc_t(d)); }
constexpr inline fourcc_t make_fourcc(const char (&s)[5]) { return make_fourcc(s[0], s[1], s[2], s[3]); }
}
