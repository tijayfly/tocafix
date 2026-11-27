#include "disc.h"
#include <algorithm>
#include <cstring>
#include <memory>

namespace disc {
namespace {

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE x) : h(x) {}
    ~Handle() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    bool ok() const { return h != INVALID_HANDLE_VALUE; }
};

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::wstring DirName(const std::wstring& p) {
    size_t i = p.find_last_of(L"\\/");
    return i == std::wstring::npos ? L"." : p.substr(0, i);
}

bool MakeDirs(const std::wstring& path) {
    if (path.empty()) return true;
    DWORD a = GetFileAttributesW(path.c_str());
    if (a != INVALID_FILE_ATTRIBUTES) return (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    size_t i = path.find_last_of(L"\\/");
    if (i != std::wstring::npos && i > 2) {
        if (!MakeDirs(path.substr(0, i))) return false;
    }
    return CreateDirectoryW(path.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

uint64_t FileSize(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return 0;
    return (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
}

bool ReadAt(HANDLE h, uint64_t off, void* buf, DWORD n) {
    LARGE_INTEGER li; li.QuadPart = (LONGLONG)off;
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    DWORD got = 0;
    return ReadFile(h, buf, n, &got, nullptr) && got == n;
}

bool WriteAll(HANDLE h, const void* buf, DWORD n) {
    DWORD put = 0;
    return WriteFile(h, buf, n, &put, nullptr) && put == n;
}

uint32_t Le32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24); }

// ---- ISO 9660 over a cue track ----
class SectorReader {
public:
    SectorReader(const Track& t)
        : t_(t), h_(CreateFileW(t.file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_FLAG_SEQUENTIAL_SCAN, nullptr)) {}
    bool ok() const { return h_.ok(); }
    // Read `count` 2048-byte user-data sectors starting at `lba` into out.
    bool Read(uint32_t lba, uint32_t count, uint8_t* out) {
        if (t_.sectorSize == 2048) {
            return ReadAt(h_.h, (uint64_t(t_.start) + lba) * 2048, out, count * 2048);
        }
        raw_.resize(size_t(count) * t_.sectorSize);
        if (!ReadAt(h_.h, (uint64_t(t_.start) + lba) * t_.sectorSize, raw_.data(), (DWORD)raw_.size())) return false;
        for (uint32_t i = 0; i < count; ++i)
            memcpy(out + size_t(i) * 2048, raw_.data() + size_t(i) * t_.sectorSize + t_.dataOffset, 2048);
        return true;
    }
private:
    const Track& t_;
    Handle h_;
    std::vector<uint8_t> raw_;
};

struct IsoFile { std::wstring rel; uint32_t lba; uint32_t size; };

bool WalkDir(SectorReader& r, uint32_t lba, uint32_t size, const std::wstring& rel,
             std::vector<IsoFile>& files, std::vector<std::wstring>& dirs, int depth, std::wstring& err) {
    if (depth > 16) { err = L"ISO directory tree too deep"; return false; }
    uint32_t sectors = (size + 2047) / 2048;
    std::vector<uint8_t> buf(size_t(sectors) * 2048);
    if (!r.Read(lba, sectors, buf.data())) { err = L"Failed to read ISO directory"; return false; }
    size_t pos = 0;
    while (pos < size) {
        uint8_t len = buf[pos];
        if (len == 0) { pos = (pos / 2048 + 1) * 2048; continue; }  // records don't cross sectors
        if (pos + len > buf.size() || len < 34) break;
        const uint8_t* rec = &buf[pos];
        uint32_t elba = Le32(rec + 2), esize = Le32(rec + 10);
        bool isDir = (rec[25] & 2) != 0;
        uint8_t nlen = rec[32];
        std::string name((const char*)rec + 33, nlen);
        pos += len;
        if (nlen == 1 && (name[0] == 0 || name[0] == 1)) continue;  // . and ..
        size_t semi = name.find(';');
        if (semi != std::string::npos) name.resize(semi);
        if (!name.empty() && name.back() == '.') name.pop_back();
        std::wstring child = rel.empty() ? Widen(name) : rel + L"\\" + Widen(name);
        if (isDir) {
            dirs.push_back(child);
            if (!WalkDir(r, elba, esize, child, files, dirs, depth + 1, err)) return false;
        } else {
            files.push_back({child, elba, esize});
        }
    }
    return true;
}

void WriteWavHeader(HANDLE h, uint32_t dataBytes) {
    uint8_t hdr[44];
    auto put32 = [&](int o, uint32_t v) { hdr[o] = v; hdr[o+1] = v >> 8; hdr[o+2] = v >> 16; hdr[o+3] = v >> 24; };
    auto put16 = [&](int o, uint16_t v) { hdr[o] = v & 0xff; hdr[o+1] = v >> 8; };
    memcpy(hdr, "RIFF", 4); put32(4, 36 + dataBytes); memcpy(hdr + 8, "WAVEfmt ", 8);
    put32(16, 16); put16(20, 1); put16(22, 2); put32(24, 44100); put32(28, 44100 * 4); put16(32, 4); put16(34, 16);
    memcpy(hdr + 36, "data", 4); put32(40, dataBytes);
    WriteAll(h, hdr, 44);
}

void CollectTree(const std::wstring& root, const std::wstring& rel, std::vector<std::wstring>& files,
                 std::vector<std::wstring>& dirs, uint64_t& total) {
    WIN32_FIND_DATAW fd;
    std::wstring pat = root + (rel.empty() ? L"" : L"\\" + rel) + L"\\*";
    HANDLE f = FindFirstFileW(pat.c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        std::wstring child = rel.empty() ? n : rel + L"\\" + n;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            dirs.push_back(child);
            CollectTree(root, child, files, dirs, total);
        } else {
            files.push_back(child);
            total += (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

} // namespace

bool ParseCue(const std::wstring& cuePath, std::vector<Track>& tracks, std::wstring& err) {
    tracks.clear();
    Handle h(CreateFileW(cuePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!h.ok()) { err = L"Cannot open the .cue file"; return false; }
    uint64_t sz = FileSize(cuePath);
    if (sz == 0 || sz > 1 << 20) { err = L"The .cue file looks invalid"; return false; }
    std::string text(size_t(sz), '\0');
    DWORD got = 0;
    if (!ReadFile(h.h, &text[0], (DWORD)sz, &got, nullptr)) { err = L"Cannot read the .cue file"; return false; }

    std::wstring dir = DirName(cuePath), curFile;
    Track* cur = nullptr;
    size_t p = 0;
    while (p < text.size()) {
        size_t e = text.find_first_of("\r\n", p);
        std::string line = text.substr(p, e == std::string::npos ? std::string::npos : e - p);
        p = (e == std::string::npos) ? text.size() : e + 1;
        size_t s = line.find_first_not_of(" \t");
        if (s == std::string::npos) continue;
        line = line.substr(s);
        auto starts = [&](const char* k) { return _strnicmp(line.c_str(), k, strlen(k)) == 0; };
        if (starts("FILE ")) {
            std::string name;
            size_t q1 = line.find('"'), q2 = line.rfind('"');
            if (q1 != std::string::npos && q2 > q1) name = line.substr(q1 + 1, q2 - q1 - 1);
            else { size_t sp = line.find(' ', 5); name = line.substr(5, sp == std::string::npos ? std::string::npos : sp - 5); }
            std::wstring wn = Widen(name);
            curFile = (wn.size() > 1 && wn[1] == L':') ? wn : dir + L"\\" + wn;
        } else if (starts("TRACK ")) {
            Track t;
            t.number = atoi(line.c_str() + 6);
            t.file = curFile;
            if (line.find("AUDIO") != std::string::npos) { t.audio = true; t.sectorSize = 2352; t.dataOffset = 0; }
            else if (line.find("MODE1/2048") != std::string::npos) { t.sectorSize = 2048; t.dataOffset = 0; }
            else if (line.find("MODE1/2352") != std::string::npos) { t.sectorSize = 2352; t.dataOffset = 16; }
            else if (line.find("MODE2/2352") != std::string::npos) { t.sectorSize = 2352; t.dataOffset = 24; }
            else { err = L"Unsupported track mode in .cue"; return false; }
            tracks.push_back(t);
            cur = &tracks.back();
        } else if (starts("INDEX 01") && cur) {
            int m = 0, sec = 0, f = 0;
            if (sscanf(line.c_str() + 8, " %d:%d:%d", &m, &sec, &f) != 3) { err = L"Bad INDEX in .cue"; return false; }
            cur->start = uint32_t((m * 60 + sec) * 75 + f);
        }
    }
    if (tracks.empty()) { err = L"No tracks in .cue"; return false; }
    for (size_t i = 0; i < tracks.size(); ++i) {
        Track& t = tracks[i];
        if (GetFileAttributesW(t.file.c_str()) == INVALID_FILE_ATTRIBUTES) { err = L"Missing image file: " + t.file; return false; }
        if (i + 1 < tracks.size() && tracks[i + 1].file == t.file) {
            t.length = tracks[i + 1].start - t.start;
        } else {
            uint64_t sectors = FileSize(t.file) / t.sectorSize;
            t.length = sectors > t.start ? uint32_t(sectors - t.start) : 0;
        }
    }
    return true;
}

bool ExtractDataTrack(const Track& t, const std::wstring& outDir, const Progress& prog, std::wstring& err) {
    SectorReader r(t);
    if (!r.ok()) { err = L"Cannot open image file"; return false; }
    uint8_t pvd[2048];
    if (!r.Read(16, 1, pvd) || pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5) != 0) {
        err = L"Data track is not an ISO 9660 filesystem"; return false;
    }
    std::vector<IsoFile> files;
    std::vector<std::wstring> dirs;
    if (!WalkDir(r, Le32(pvd + 156 + 2), Le32(pvd + 156 + 10), L"", files, dirs, 0, err)) return false;

    if (!MakeDirs(outDir)) { err = L"Cannot create " + outDir; return false; }
    for (auto& d : dirs) if (!MakeDirs(outDir + L"\\" + d)) { err = L"Cannot create " + d; return false; }

    uint64_t total = 0, done = 0;
    for (auto& f : files) total += f.size;
    const uint32_t kChunk = 64;
    std::vector<uint8_t> buf(kChunk * 2048);
    for (auto& f : files) {
        if (prog && !prog(done, total, f.rel)) { err = L"Cancelled"; return false; }
        Handle out(CreateFileW((outDir + L"\\" + f.rel).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr));
        if (!out.ok()) { err = L"Cannot write " + f.rel; return false; }
        uint32_t left = f.size, lba = f.lba;
        while (left) {
            uint32_t sectors = std::min<uint32_t>(kChunk, (left + 2047) / 2048);
            if (!r.Read(lba, sectors, buf.data())) { err = L"Read error in " + f.rel; return false; }
            DWORD n = std::min<uint32_t>(left, sectors * 2048);
            if (!WriteAll(out.h, buf.data(), n)) { err = L"Write error in " + f.rel; return false; }
            left -= n; lba += sectors; done += n;
        }
    }
    if (prog) prog(total, total, L"");
    return true;
}

bool RipAudioTracks(const std::vector<Track>& tracks, const std::wstring& outDir, const Progress& prog, std::wstring& err) {
    if (!MakeDirs(outDir)) { err = L"Cannot create " + outDir; return false; }
    uint64_t total = 0, done = 0;
    for (auto& t : tracks) if (t.audio) total += uint64_t(t.length) * 2352;
    std::vector<uint8_t> buf(75 * 2352);
    for (auto& t : tracks) {
        if (!t.audio) continue;
        wchar_t name[32];
        swprintf(name, 32, L"track%02d.wav", t.number);
        if (prog && !prog(done, total, name)) { err = L"Cancelled"; return false; }
        Handle in(CreateFileW(t.file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        Handle out(CreateFileW((outDir + L"\\" + name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr));
        if (!in.ok() || !out.ok()) { err = std::wstring(L"Cannot rip ") + name; return false; }
        uint32_t bytes = t.length * 2352;
        WriteWavHeader(out.h, bytes);
        uint64_t off = uint64_t(t.start) * 2352;
        uint32_t left = bytes;
        while (left) {
            DWORD n = std::min<uint32_t>(left, (uint32_t)buf.size());
            if (!ReadAt(in.h, off, buf.data(), n) || !WriteAll(out.h, buf.data(), n)) { err = std::wstring(L"I/O error ripping ") + name; return false; }
            off += n; left -= n; done += n;
            if (prog && !prog(done, total, name)) { err = L"Cancelled"; return false; }
        }
    }
    return true;
}

bool CopyFromDrive(const std::wstring& drive, const std::wstring& outDir, const Progress& prog, std::wstring& err) {
    std::wstring root = drive;  // "D:"
    std::vector<std::wstring> files, dirs;
    uint64_t total = 0, done = 0;
    CollectTree(root, L"", files, dirs, total);
    if (files.empty()) { err = L"Nothing readable on " + drive; return false; }
    if (!MakeDirs(outDir)) { err = L"Cannot create " + outDir; return false; }
    for (auto& d : dirs) MakeDirs(outDir + L"\\" + d);
    for (auto& f : files) {
        if (prog && !prog(done, total, f)) { err = L"Cancelled"; return false; }
        std::wstring dst = outDir + L"\\" + f;
        if (!CopyFileW((root + L"\\" + f).c_str(), dst.c_str(), FALSE)) { err = L"Cannot copy " + f; return false; }
        SetFileAttributesW(dst.c_str(), FILE_ATTRIBUTE_NORMAL);  // CD files come across read-only
        done += FileSize(dst);
    }
    if (prog) prog(total, total, L"");
    return true;
}

std::vector<std::wstring> FindTocaDrives() {
    std::vector<std::wstring> out;
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[4] = {wchar_t(L'A' + i), L':', L'\\', 0};
        if (GetDriveTypeW(root) != DRIVE_CDROM) continue;
        std::wstring exe = std::wstring(root) + L"TOURCARS.EXE";
        UINT old = SetErrorMode(SEM_FAILCRITICALERRORS);
        DWORD a = GetFileAttributesW(exe.c_str());
        SetErrorMode(old);
        if (a != INVALID_FILE_ATTRIBUTES) out.push_back(std::wstring(root, 2));
    }
    return out;
}

} // namespace disc
