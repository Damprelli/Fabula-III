#pragma once
#include <string>
namespace nx {
void VfsMount(const std::string& name, const std::wstring& host_dir);   // "game:" -> host directory
std::wstring VfsResolve(std::string guest_path);                          // "" if unknown device
}
