#pragma once
namespace tflog {
void Open();
void Close();
void Write(const char* fmt, ...);
}
#define TFLOG(...) tflog::Write(__VA_ARGS__)
