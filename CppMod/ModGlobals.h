// Общее состояние мода, которое делят dllmain.cpp, ZoneSaves.cpp и ModOverlay.cpp (определения — в dllmain.cpp)
#pragma once
#include "Networking/Net.h"

#include <string>

extern Net::Config g_net_config;
extern Net::Events g_net_events;
extern std::string g_version; // ModVersion для окна статуса, ASCII
