#pragma once
#include <windows.h>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace disc {

struct Track {
    int number = 0;
    bool audio = false;
    int sectorSize = 2352;   // bytes per sector in the image file
    int dataOffset = 16;     // offset of the 2048-byte user data (MODE1/2352 = 16, MODE1/2048 = 0)
    std::wstring file;       // image file this track lives in
    uint32_t start = 0;      // first sector (INDEX 01) within that file
    uint32_t length = 0;     // sectors
};

// Progress: (done, total, current item). Return false to cancel.
using Progress = std::function<bool(uint64_t done, uint64_t total, const std::wstring& item)>;

bool ParseCue(const std::wstring& cuePath, std::vector<Track>& tracks, std::wstring& err);

// Extract the ISO 9660 filesystem of the first data track into outDir.
bool ExtractDataTrack(const Track& t, const std::wstring& outDir, const Progress& prog, std::wstring& err);

// Write every audio track as outDir\trackNN.wav (44.1 kHz, 16-bit stereo).
bool RipAudioTracks(const std::vector<Track>& tracks, const std::wstring& outDir, const Progress& prog, std::wstring& err);

// Physical drive (e.g. L"D:"): copy the filesystem into outDir. Audio ripping from a drive is a later milestone.
bool CopyFromDrive(const std::wstring& drive, const std::wstring& outDir, const Progress& prog, std::wstring& err);

// Drive letters (L"D:") of CD-ROM drives that contain TOURCARS.EXE.
std::vector<std::wstring> FindTocaDrives();

} // namespace disc
