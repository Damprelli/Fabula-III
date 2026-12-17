// Native runtime: XEX2 image loader.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
namespace nx {
struct XexImage { std::vector<uint8_t> image; uint32_t base = 0, entry = 0; };
bool LoadXexImage(const std::wstring& path, XexImage& out, std::string& error);
}
