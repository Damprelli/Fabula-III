#pragma once
// Set in Fable3App::OnPostSetup; used by the guest-function hooks in src/*.cpp.
namespace rex::system {
class IGraphicsSystem;
}
inline rex::system::IGraphicsSystem* g_fable3_graphics = nullptr;
// src/timer_resolution.cpp: 0.5 ms Windows timer resolution (cvar fable3_high_timer_resolution).
void Fable3RaiseTimerResolution();
