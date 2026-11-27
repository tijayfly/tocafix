#pragma once
#include <windows.h>
#include <functional>
#include <string>

// Converts one of the game's Indeo 4.1 AVIs to an MJPEG AVI (soundtrack copied). progress gets 0..1.
bool ConvertVideo(const std::wstring& src, const std::wstring& dst, const std::function<void(double)>& progress);
