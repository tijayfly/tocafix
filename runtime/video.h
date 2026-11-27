#pragma once
#include <windows.h>
#include <mmsystem.h>

// Plays converted (MJPEG) videos in place of MCI avivideo. Returns true if it handled the command.
bool VideoMci(MCIDEVICEID id, UINT msg, DWORD_PTR flags, DWORD_PTR param, MCIERROR& result);
