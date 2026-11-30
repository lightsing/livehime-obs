#pragma once
#include <obs-frontend-api.h>

extern "C" __declspec(dllexport) void livehime_rtc_frontend_event(obs_frontend_event event);
extern "C" __declspec(dllexport) void livehime_rtc_frontend_clear();
