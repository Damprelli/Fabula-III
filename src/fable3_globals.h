#pragma once
// Set in Fable3App::OnPostSetup; used by the guest-function hooks in src/*.cpp.
namespace rex::system {
class IGraphicsSystem;
}
inline rex::system::IGraphicsSystem* g_fable3_graphics = nullptr;
