/*
 * deluge - full-screen desktop front end for the Synthstrom Deluge emulator.
 * Developer: byte
 *
 * How it works
 * ------------
 * The hardware emulation is done by the delugemu QEMU machine model
 * (qemu-system-arm -M deluge, GPL-2.0-or-later), which boots the unmodified
 * Deluge firmware image (.bin/.elf). This program:
 *
 *   - starts that emulator hidden (no QEMU window), with a VNC server on
 *     127.0.0.1 and a QMP control socket;
 *   - reads the emulator's front-panel framebuffer over VNC and samples the
 *     live hardware state from it (OLED pixels, pad RGB, button LEDs, gold
 *     knob meters, monitor level);
 *   - draws its own full-screen panel in the Deluge layout, in a warm-grey /
 *     charcoal / orange colour scheme, with muted pad colours;
 *   - sends mouse and keyboard input back to the emulator as VNC pointer and
 *     raw-scancode key events at the matching panel coordinates.
 *
 * Audio goes straight from QEMU to the Windows audio device (DirectSound).
 * The SD card is a folder on disk, snapshotted into a FAT32 image for each
 * session and written back afterwards (mkfs.fat + mcopy from the emulator
 * bundle).
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <commdlg.h>
#include <urlmon.h>
#include <winioctl.h>
#include <gdiplus.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <math.h>
#include <string>
#include <vector>

using namespace Gdiplus;
typedef std::wstring wstr;

/* ------------------------------------------------------------------------ */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------ */

static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }
static inline float fclamp(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static wstr fmt(const wchar_t *f, ...)
{
    wchar_t buf[2048];
    va_list ap;
    va_start(ap, f);
    _vsnwprintf(buf, 2047, f, ap);
    va_end(ap);
    buf[2047] = 0;
    return buf;
}

static bool file_exists(const wstr &p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool dir_exists(const wstr &p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static wstr path_join(const wstr &a, const wstr &b)
{
    if (a.empty()) return b;
    if (a.back() == L'\\' || a.back() == L'/') return a + b;
    return a + L"\\" + b;
}

static wstr base_name(const wstr &p)
{
    size_t i = p.find_last_of(L"\\/");
    return i == wstr::npos ? p : p.substr(i + 1);
}

static wstr dir_name(const wstr &p)
{
    size_t i = p.find_last_of(L"\\/");
    return i == wstr::npos ? L"." : p.substr(0, i);
}

static wstr strip_trailing_slash(wstr p)
{
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    return p;
}

static wstr upper(wstr s)
{
    for (auto &c : s) c = (wchar_t)towupper(c);
    return s;
}

static bool ends_with_ci(const wstr &s, const wchar_t *suffix)
{
    size_t n = wcslen(suffix);
    if (s.size() < n) return false;
    return _wcsicmp(s.c_str() + s.size() - n, suffix) == 0;
}

static void mkdirs(const wstr &p)
{
    SHCreateDirectoryExW(NULL, p.c_str(), NULL);
}

/* Windows command-line quoting (CommandLineToArgvW rules). */
static void append_arg(wstr &cmd, const wstr &arg)
{
    if (!cmd.empty()) cmd += L' ';
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == wstr::npos) {
        cmd += arg;
        return;
    }
    cmd += L'"';
    for (size_t i = 0;; i++) {
        size_t nbs = 0;
        while (i < arg.size() && arg[i] == L'\\') { i++; nbs++; }
        if (i == arg.size()) { cmd.append(nbs * 2, L'\\'); break; }
        if (arg[i] == L'"') { cmd.append(nbs * 2 + 1, L'\\'); cmd += L'"'; }
        else { cmd.append(nbs, L'\\'); cmd += arg[i]; }
    }
    cmd += L'"';
}

/* Run a helper program hidden and wait. Returns exit code, or -1. */
static int run_hidden(const wstr &exe, const std::vector<wstr> &args, const wstr &cwd,
                      HANDLE logFile, DWORD timeoutMs = INFINITE)
{
    wstr cmd;
    append_arg(cmd, exe);
    for (auto &a : args) append_arg(cmd, a);
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (logFile) {
        si.dwFlags |= STARTF_USESTDHANDLES;
        si.hStdOutput = logFile;
        si.hStdError = logFile;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    if (!CreateProcessW(exe.c_str(), buf.data(), NULL, NULL, logFile ? TRUE : FALSE,
                        CREATE_NO_WINDOW, NULL, cwd.empty() ? NULL : cwd.c_str(), &si, &pi)) {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, timeoutMs);
    DWORD code = (DWORD)-1;
    GetExitCodeProcess(pi.hProcess, &code);
    if (code == STILL_ACTIVE) { TerminateProcess(pi.hProcess, 1); code = (DWORD)-1; }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}

/* ------------------------------------------------------------------------ */
/* Paths and settings                                                        */
/* ------------------------------------------------------------------------ */

static wstr g_exeDir, g_dataDir, g_emuDir, g_iniPath, g_logDir, g_fwDir;

struct Settings {
    wstr firmware;
    wstr sdFolder;
    int lowLatency = 0;
    int stableClock = 0;
    int autoPower = 1;
    int writeBack = 1;
    int hints = 1;
    int padNatural = 0;
    int midi = 0;
    wstr midiSpec = L"udp:127.0.0.1:1999";
    wstr audio = L"auto";
    int fullscreen = 1;
} g_set;

static wstr ini_get(const wchar_t *key, const wstr &def)
{
    wchar_t buf[2048];
    GetPrivateProfileStringW(L"deluge", key, def.c_str(), buf, 2048, g_iniPath.c_str());
    return buf;
}
static int ini_geti(const wchar_t *key, int def)
{
    return (int)GetPrivateProfileIntW(L"deluge", key, def, g_iniPath.c_str());
}
static void ini_set(const wchar_t *key, const wstr &v)
{
    WritePrivateProfileStringW(L"deluge", key, v.c_str(), g_iniPath.c_str());
}

static void settings_load()
{
    g_set.firmware = ini_get(L"Firmware", L"");
    g_set.sdFolder = ini_get(L"SdFolder", path_join(g_dataDir, L"sdcard_rw"));
    g_set.lowLatency = ini_geti(L"LowLatency", 0);
    g_set.stableClock = ini_geti(L"StableClock", 0);
    g_set.autoPower = ini_geti(L"AutoPower", 1);
    g_set.writeBack = ini_geti(L"WriteBack", 1);
    g_set.hints = ini_geti(L"KeyHints", 1);
    g_set.padNatural = ini_geti(L"NaturalPads", 0);
    g_set.midi = ini_geti(L"Midi", 0);
    g_set.midiSpec = ini_get(L"MidiSpec", L"udp:127.0.0.1:1999");
    g_set.audio = ini_get(L"Audio", L"auto");
    if (ini_geti(L"AudioCfg", 0) < 2) g_set.audio = L"auto"; /* older builds defaulted to dsound */
    g_set.fullscreen = ini_geti(L"Fullscreen", 1);
}

static void settings_save()
{
    ini_set(L"Firmware", g_set.firmware);
    ini_set(L"SdFolder", g_set.sdFolder);
    ini_set(L"LowLatency", fmt(L"%d", g_set.lowLatency));
    ini_set(L"StableClock", fmt(L"%d", g_set.stableClock));
    ini_set(L"AutoPower", fmt(L"%d", g_set.autoPower));
    ini_set(L"WriteBack", fmt(L"%d", g_set.writeBack));
    ini_set(L"KeyHints", fmt(L"%d", g_set.hints));
    ini_set(L"NaturalPads", fmt(L"%d", g_set.padNatural));
    ini_set(L"Midi", fmt(L"%d", g_set.midi));
    ini_set(L"MidiSpec", g_set.midiSpec);
    ini_set(L"Audio", g_set.audio);
    ini_set(L"AudioCfg", L"2");
    ini_set(L"Fullscreen", fmt(L"%d", g_set.fullscreen));
}

static bool dir_writable(const wstr &d)
{
    wstr probe = path_join(d, L".deluge_write_test");
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

static void init_paths()
{
    wchar_t buf[MAX_PATH * 2];
    GetModuleFileNameW(NULL, buf, MAX_PATH * 2);
    g_exeDir = dir_name(buf);
    g_emuDir = path_join(g_exeDir, L"emulator");
    g_fwDir = path_join(g_exeDir, L"firmware");
    if (dir_writable(g_exeDir)) {
        g_dataDir = g_exeDir;
    } else {
        wchar_t *la = NULL;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, NULL, &la))) {
            g_dataDir = path_join(la, L"deluge");
            CoTaskMemFree(la);
        } else {
            g_dataDir = g_exeDir;
        }
        mkdirs(g_dataDir);
    }
    g_iniPath = path_join(g_dataDir, L"deluge.ini");
    g_logDir = path_join(g_dataDir, L"logs");
    mkdirs(g_logDir);
}

/* ------------------------------------------------------------------------ */
/* Firmware inspection                                                       */
/* ------------------------------------------------------------------------ */

struct FwInfo {
    bool exists = false, valid = false, elf = false, sevenSeg = false;
    uint32_t start = 0, end = 0, entry = 0, size = 0;
    wstr version;
    wstr problem;
};

static FwInfo fw_inspect(const wstr &path)
{
    FwInfo fi;
    if (path.empty()) { fi.problem = L"NO FIRMWARE"; return fi; }
    FILE *f = _wfopen(path.c_str(), L"rb");
    if (!f) { fi.problem = L"FILE NOT FOUND"; return fi; }
    fi.exists = true;
    std::vector<uint8_t> d;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n > 0 && n < 64 * 1024 * 1024) {
        d.resize((size_t)n);
        if (fread(d.data(), 1, d.size(), f) != d.size()) d.clear();
    }
    fclose(f);
    fi.size = (uint32_t)d.size();
    fi.sevenSeg = upper(base_name(path)).find(L"7SEG") != wstr::npos;
    if (d.size() < 0x50) { fi.problem = L"FILE TOO SMALL"; return fi; }
    auto rd32 = [&](size_t o) { return (uint32_t)d[o] | ((uint32_t)d[o + 1] << 8) |
                                      ((uint32_t)d[o + 2] << 16) | ((uint32_t)d[o + 3] << 24); };
    if (d[0] == 0x7f && d[1] == 'E' && d[2] == 'L' && d[3] == 'F') {
        fi.elf = true;
        fi.valid = true;
    } else {
        const char *sig = ".BootLoad_ValidProgramTest.";
        if (memcmp(&d[0x2c], sig, strlen(sig)) != 0) {
            fi.problem = L"NOT A DELUGE IMAGE";
            return fi;
        }
        fi.start = rd32(0x20);
        fi.end = rd32(0x24);
        fi.entry = rd32(0x28);
        const uint32_t sram = 0x20000000u, sramSize = 3u * 1024 * 1024;
        if (fi.start < sram || fi.start + fi.size > sram + sramSize ||
            fi.entry < fi.start || fi.entry >= fi.start + fi.size) {
            fi.problem = L"BAD BOOT HEADER";
            return fi;
        }
        fi.valid = true;
    }
    /* Version: first NUL-terminated string that looks like N.N.N[-x]. */
    for (size_t i = 0; i + 5 < d.size() && fi.version.empty(); i++) {
        if (i > 0 && d[i - 1] != 0) continue;
        size_t j = i;
        if (d[j] == 'c' || d[j] == 'v' || d[j] == 'V') j++;
        int dots = 0, digits = 0;
        size_t k = j;
        while (k < d.size() && k - i < 24 && (isdigit(d[k]) || d[k] == '.')) {
            if (d[k] == '.') dots++; else digits++;
            k++;
        }
        if (dots == 2 && digits >= 3 && k < d.size() && d[k] == 0 && isdigit(d[j])) {
            for (size_t m = i; m < k; m++) fi.version += (wchar_t)d[m];
        }
    }
    return fi;
}

static std::vector<wstr> fw_list()
{
    std::vector<wstr> out;
    const wchar_t *pats[] = { L"*.bin", L"*.elf" };
    for (auto p : pats) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(path_join(g_fwDir, p).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                out.push_back(path_join(g_fwDir, fd.cFileName));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return out;
}

/* ------------------------------------------------------------------------ */
/* Panel layout (logical coordinates == delugemu skin coordinates)           */
/* ------------------------------------------------------------------------ */

static const int CW = 2270, CH = 1730;

enum Kind { K_BTN, K_ENC, K_GOLD, K_MASTER };

struct Ctl {
    const char *id;
    const wchar_t *l1, *l2; /* label line(s) */
    const wchar_t *hint;    /* keyboard hint (orange sub-label) */
    int cx, cy;
    Kind kind;
    float angle;            /* encoder indicator angle (visual only) */
};

static Ctl g_ctl[] = {
    /* MOD buttons (gold knob assignment). */
    { "MOD0", L"MOD", L"1", L"F1", 321, 332, K_BTN, 0 },
    { "MOD1", L"MOD", L"2", L"F2", 412, 332, K_BTN, 0 },
    { "MOD2", L"MOD", L"3", L"F3", 503, 332, K_BTN, 0 },
    { "MOD3", L"MOD", L"4", L"F4", 593, 332, K_BTN, 0 },
    { "MOD4", L"MOD", L"5", L"F5", 684, 332, K_BTN, 0 },
    { "MOD5", L"MOD", L"6", L"F6", 775, 332, K_BTN, 0 },
    { "MOD6", L"MOD", L"7", L"F7", 865, 332, K_BTN, 0 },
    { "MOD7", L"MOD", L"8", L"F8", 956, 332, K_BTN, 0 },
    { "AFFECT_ENTIRE", L"AFFECT", L"ENTIRE", L"A", 684, 468, K_BTN, 0 },
    { "SESSION_VIEW", L"SONG", NULL, L"TAB", 865, 424, K_BTN, 0 },
    { "CLIP_VIEW", L"CLIP", NULL, L"C", 865, 515, K_BTN, 0 },
    { "KEYBOARD", L"KEY-", L"BOARD", L"K", 1045, 516, K_BTN, 0 },
    { "SYNTH", L"SYNTH", NULL, L"Q", 1187, 424, K_BTN, 0 },
    { "KIT", L"KIT", NULL, L"W", 1268, 424, K_BTN, 0 },
    { "MIDI", L"MIDI", NULL, L"E", 1350, 424, K_BTN, 0 },
    { "CV", L"CV", NULL, L"T", 1432, 424, K_BTN, 0 },
    { "SCALE_MODE", L"SCALE", NULL, L"M", 1205, 515, K_BTN, 0 },
    { "CROSS_SCREEN", L"CROSS", L"SCREEN", L"X", 1350, 515, K_BTN, 0 },
    { "BACK", L"BACK", NULL, L"BKSP", 1529, 241, K_BTN, 0 },
    { "LOAD", L"LOAD", NULL, L"L", 1529, 332, K_BTN, 0 },
    { "SAVE", L"SAVE", NULL, L"S", 1529, 424, K_BTN, 0 },
    { "LEARN", L"LEARN", NULL, L"N", 1529, 515, K_BTN, 0 },
    { "TAP_TEMPO", L"TAP", L"TEMPO", L"Y", 1812, 332, K_BTN, 0 },
    { "SYNC_SCALING", L"SYNC", L"SCALE", L"G", 1812, 424, K_BTN, 0 },
    { "TRIPLETS", L"TRIP-", L"LETS", L"U", 1812, 515, K_BTN, 0 },
    { "PLAY", L"PLAY", NULL, L"SPACE", 2072, 332, K_BTN, 0 },
    { "RECORD", L"RECORD", NULL, L"R", 2072, 424, K_BTN, 0 },
    { "SHIFT", L"SHIFT", NULL, L"SHIFT", 2072, 515, K_BTN, 0 },
    /* Encoders. */
    { "Y_ENC", L"VERTICAL", NULL, L"\x2191\x2193  push .", 94, 469, K_ENC, 0 },
    { "X_ENC", L"HORIZONTAL", NULL, L"\x2190\x2192  push ,", 321, 196, K_ENC, 0 },
    { "MOD_ENCODER_0", L"LOWER", NULL, L"PGUP/PGDN  push /", 549, 469, K_GOLD, 0 },
    { "MOD_ENCODER_1", L"UPPER", NULL, L"HOME/END  push '", 775, 196, K_GOLD, 0 },
    { "SELECT_ENC", L"SELECT", NULL, L"[ ]  push ENTER", 1067, 331, K_ENC, 0 },
    { "TEMPO_ENC", L"TEMPO", NULL, L"- =  push \\", 1811, 196, K_ENC, 0 },
    { "MASTER", L"VOLUME", NULL, NULL, 2073, 195, K_MASTER, 0 },
};
static const int NCTL = sizeof(g_ctl) / sizeof(g_ctl[0]);

static const int BTN_W = 74, BTN_H = 46;
static const int PAD_SIZE = 90;
static const int OLED_BX0 = 1120, OLED_BY0 = 150, OLED_BX1 = 1484, OLED_BY1 = 372;

/* delugemu skin geometry used for sampling. */
static const int SK_OLED_X = 1171, SK_OLED_Y = 268;
static const int SK_PAD_X0 = 98, SK_PAD_DX = 119, SK_PAD_Y0 = 632, SK_PAD_DY = 119;
static const int SK_SIDE_X0 = 2073;
static const int SK_MASTER_CX = 2073, SK_MASTER_CY = 195, SK_MASTER_R = 62;

static int ctl_radius(const Ctl &c)
{
    switch (c.kind) {
    case K_ENC: return 50;
    case K_GOLD: return 54;
    case K_MASTER: return 56;
    default: return 0;
    }
}

static void pad_center(int col, int row, int *x, int *y)
{
    int scr = 7 - row;
    *y = SK_PAD_Y0 + scr * SK_PAD_DY;
    *x = col < 16 ? SK_PAD_X0 + col * SK_PAD_DX : SK_SIDE_X0 + (col - 16) * SK_PAD_DX;
}

/* ------------------------------------------------------------------------ */
/* Live emulator view (sampled from the VNC framebuffer)                     */
/* ------------------------------------------------------------------------ */

struct View {
    uint8_t oled[48][128];
    uint32_t pad[18][8];
    uint8_t led[NCTL];
    uint8_t gold[2][4];
    int master;
    bool have;
};

static View g_view;

/* VNC framebuffer. */
static CRITICAL_SECTION g_fbLock;
static std::vector<uint32_t> g_fb;
static int g_fbW = 0, g_fbH = 0;
static volatile LONG g_fbSeq = 0;
static LONG g_fbSeqSeen = -1;

static inline uint32_t fb_px(int x, int y)
{
    if (x < 0 || y < 0 || x >= g_fbW || y >= g_fbH) return 0;
    return g_fb[(size_t)y * g_fbW + x] & 0xffffff;
}
static inline int lum(uint32_t p)
{
    int r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
    return (r * 3 + g * 6 + b) / 10;
}
static inline int maxc(uint32_t p)
{
    return imax(imax((p >> 16) & 255, (p >> 8) & 255), p & 255);
}

static void view_sample()
{
    EnterCriticalSection(&g_fbLock);
    if (g_fbW < 2256 || g_fbH < 1584) { LeaveCriticalSection(&g_fbLock); return; }
    View v = {};
    for (int y = 0; y < 48; y++)
        for (int x = 0; x < 128; x++)
            v.oled[y][x] = ((fb_px(SK_OLED_X + 2 * x, SK_OLED_Y + 2 * y) >> 8) & 255) > 128;
    for (int c = 0; c < 18; c++)
        for (int r = 0; r < 8; r++) {
            int px, py;
            pad_center(c, r, &px, &py);
            int rs = 0, gs = 0, bs = 0, n = 0;
            for (int dy = -12; dy <= 12; dy += 12)
                for (int dx = -12; dx <= 12; dx += 12) {
                    uint32_t p = fb_px(px + dx, py + dy);
                    rs += (p >> 16) & 255; gs += (p >> 8) & 255; bs += p & 255; n++;
                }
            v.pad[c][r] = ((rs / n) << 16) | ((gs / n) << 8) | (bs / n);
        }
    for (int i = 0; i < NCTL; i++) {
        if (g_ctl[i].kind != K_BTN) continue;
        v.led[i] = maxc(fb_px(g_ctl[i].cx, g_ctl[i].cy + 8)) > 60;
    }
    static const int gx[2] = { 446, 671 };
    static const int gy[2][4] = { { 523, 486, 449, 412 }, { 251, 214, 177, 140 } };
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < 4; i++)
            v.gold[k][i] = (uint8_t)maxc(fb_px(gx[k], gy[k][i]));
    int segs = 16, pitch = 9, x0 = SK_MASTER_CX - ((segs - 1) * pitch) / 2;
    int my = SK_MASTER_CY + SK_MASTER_R + 16;
    for (int i = 0; i < segs; i++)
        if (maxc(fb_px(x0 + i * pitch, my)) > 120) v.master++;
    v.have = true;
    LeaveCriticalSection(&g_fbLock);
    g_view = v;
}

/* ------------------------------------------------------------------------ */
/* Sockets: VNC client and QMP                                               */
/* ------------------------------------------------------------------------ */

static SOCKET g_vnc = INVALID_SOCKET;
static CRITICAL_SECTION g_sendLock;
static bool g_extKey = false;
static int g_vncPort = 0, g_qmpPort = 0;
static uint8_t g_ptrMask = 0;
static int g_ptrX = 0, g_ptrY = 0;

static bool sock_readn(SOCKET s, void *buf, int n)
{
    char *p = (char *)buf;
    while (n > 0) {
        int r = recv(s, p, n, 0);
        if (r <= 0) return false;
        p += r;
        n -= r;
    }
    return true;
}

static bool sock_sendn(SOCKET s, const void *buf, int n)
{
    const char *p = (const char *)buf;
    while (n > 0) {
        int r = send(s, p, n, 0);
        if (r <= 0) return false;
        p += r;
        n -= r;
    }
    return true;
}

static bool sock_skip(SOCKET s, uint32_t n)
{
    char tmp[4096];
    while (n > 0) {
        int k = (int)(n > sizeof(tmp) ? sizeof(tmp) : n);
        if (!sock_readn(s, tmp, k)) return false;
        n -= k;
    }
    return true;
}

static SOCKET tcp_connect(int port)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (sockaddr *)&a, sizeof(a)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    return s;
}

static int free_port(int from, int to)
{
    for (int p = from; p <= to; p++) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_port = htons((u_short)p);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        BOOL excl = TRUE;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&excl, sizeof(excl));
        bool ok = bind(s, (sockaddr *)&a, sizeof(a)) == 0;
        closesocket(s);
        if (ok) return p;
    }
    return 0;
}

static inline void put16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v & 255; }
static inline void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static inline uint16_t get16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t get32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static void vnc_send(const void *buf, int n)
{
    EnterCriticalSection(&g_sendLock);
    if (g_vnc != INVALID_SOCKET) sock_sendn(g_vnc, buf, n);
    LeaveCriticalSection(&g_sendLock);
}

static void vnc_pointer(int x, int y, uint8_t mask)
{
    x = imax(0, imin(x, 2255));
    y = imax(0, imin(y, 1583));
    g_ptrX = x; g_ptrY = y;
    uint8_t m[6] = { 5, mask };
    put16(m + 2, (uint16_t)x);
    put16(m + 4, (uint16_t)y);
    vnc_send(m, 6);
}

static void vnc_wheel(int x, int y, int dir)
{
    uint8_t bit = dir > 0 ? 0x08 : 0x10;
    vnc_pointer(x, y, g_ptrMask | bit);
    vnc_pointer(x, y, g_ptrMask);
}

static void vnc_key(bool down, uint32_t keysym, uint32_t scancode)
{
    if (g_extKey && scancode) {
        uint8_t m[12] = { 255, 0 };
        put16(m + 2, down ? 1 : 0);
        put32(m + 4, keysym);
        put32(m + 8, scancode);
        vnc_send(m, 12);
    } else if (keysym) {
        uint8_t m[8] = { 4, (uint8_t)(down ? 1 : 0), 0, 0 };
        put32(m + 4, keysym);
        vnc_send(m, 8);
    }
}

static void vnc_request(bool incremental)
{
    uint8_t m[10] = { 3, (uint8_t)(incremental ? 1 : 0) };
    put16(m + 2, 0);
    put16(m + 4, 0);
    put16(m + 6, (uint16_t)imax(g_fbW, 1));
    put16(m + 8, (uint16_t)imax(g_fbH, 1));
    vnc_send(m, 10);
}

static HWND g_hwnd;
#define WM_APP_STATE   (WM_APP + 1)
#define WM_APP_FRAME   (WM_APP + 2)
#define WM_APP_ERROR   (WM_APP + 3)
#define WM_APP_DLDONE  (WM_APP + 4)

/* Runs the RFB session until the socket closes. */
static void vnc_session(SOCKET s)
{
    char ver[12];
    if (!sock_readn(s, ver, 12)) return;
    if (!sock_sendn(s, "RFB 003.008\n", 12)) return;
    uint8_t ntypes;
    if (!sock_readn(s, &ntypes, 1) || ntypes == 0) return;
    uint8_t types[256];
    if (!sock_readn(s, types, ntypes)) return;
    bool none = false;
    for (int i = 0; i < ntypes; i++) if (types[i] == 1) none = true;
    if (!none) return;
    uint8_t one = 1;
    if (!sock_sendn(s, &one, 1)) return;
    uint8_t res[4];
    if (!sock_readn(s, res, 4) || get32(res) != 0) return;
    uint8_t shared = 1;
    if (!sock_sendn(s, &shared, 1)) return;
    uint8_t si[24];
    if (!sock_readn(s, si, 24)) return;
    int w = get16(si), h = get16(si + 2);
    uint32_t nameLen = get32(si + 20);
    if (!sock_skip(s, nameLen)) return;

    EnterCriticalSection(&g_fbLock);
    g_fbW = w; g_fbH = h;
    g_fb.assign((size_t)w * h, 0);
    LeaveCriticalSection(&g_fbLock);

    EnterCriticalSection(&g_sendLock);
    g_vnc = s;
    g_extKey = false;
    LeaveCriticalSection(&g_sendLock);

    uint8_t pf[20] = { 0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0 };
    vnc_send(pf, 20);
    int32_t encs[] = { 0 /* raw */, -223 /* desktop size */, -258 /* qemu ext key */ };
    uint8_t se[4 + 4 * 3] = { 2, 0 };
    put16(se + 2, 3);
    for (int i = 0; i < 3; i++) put32(se + 4 + 4 * i, (uint32_t)encs[i]);
    vnc_send(se, sizeof(se));
    vnc_request(false);

    std::vector<uint8_t> row;
    for (;;) {
        uint8_t type;
        if (!sock_readn(s, &type, 1)) break;
        if (type == 0) {
            uint8_t hdr[3];
            if (!sock_readn(s, hdr, 3)) break;
            int n = get16(hdr + 1);
            bool ok = true;
            for (int i = 0; i < n && ok; i++) {
                uint8_t rh[12];
                if (!sock_readn(s, rh, 12)) { ok = false; break; }
                int rx = get16(rh), ry = get16(rh + 2), rw = get16(rh + 4), rhh = get16(rh + 6);
                int32_t enc = (int32_t)get32(rh + 8);
                if (enc == 0) {
                    row.resize((size_t)rw * 4);
                    for (int yy = 0; yy < rhh; yy++) {
                        if (rw && !sock_readn(s, row.data(), rw * 4)) { ok = false; break; }
                        EnterCriticalSection(&g_fbLock);
                        int ty = ry + yy;
                        if (ty < g_fbH) {
                            int cw = imin(rw, g_fbW - rx);
                            if (cw > 0) memcpy(&g_fb[(size_t)ty * g_fbW + rx], row.data(), (size_t)cw * 4);
                        }
                        LeaveCriticalSection(&g_fbLock);
                    }
                } else if (enc == -223) {
                    EnterCriticalSection(&g_fbLock);
                    g_fbW = rw; g_fbH = rhh;
                    g_fb.assign((size_t)rw * rhh, 0);
                    LeaveCriticalSection(&g_fbLock);
                } else if (enc == -258) {
                    g_extKey = true;
                } else {
                    ok = false; /* unexpected encoding */
                }
            }
            if (!ok) break;
            InterlockedIncrement(&g_fbSeq);
            PostMessageW(g_hwnd, WM_APP_FRAME, 0, 0);
            vnc_request(true);
        } else if (type == 1) {
            uint8_t h5[5];
            if (!sock_readn(s, h5, 5)) break;
            if (!sock_skip(s, (uint32_t)get16(h5 + 3) * 6)) break;
        } else if (type == 2) {
            /* bell */
        } else if (type == 3) {
            uint8_t h7[7];
            if (!sock_readn(s, h7, 7)) break;
            if (!sock_skip(s, get32(h7 + 3))) break;
        } else {
            break;
        }
    }
    EnterCriticalSection(&g_sendLock);
    g_vnc = INVALID_SOCKET;
    LeaveCriticalSection(&g_sendLock);
}

static bool qmp_quit(int port)
{
    SOCKET s = tcp_connect(port);
    if (s == INVALID_SOCKET) return false;
    DWORD to = 2000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof(to));
    char buf[4096];
    recv(s, buf, sizeof(buf), 0); /* greeting */
    const char *caps = "{\"execute\":\"qmp_capabilities\"}\r\n";
    sock_sendn(s, caps, (int)strlen(caps));
    recv(s, buf, sizeof(buf), 0);
    const char *quit = "{\"execute\":\"quit\"}\r\n";
    bool ok = sock_sendn(s, quit, (int)strlen(quit));
    recv(s, buf, sizeof(buf), 0);
    closesocket(s);
    return ok;
}

/* ------------------------------------------------------------------------ */
/* Emulator lifecycle                                                        */
/* ------------------------------------------------------------------------ */

enum EmuState { ES_OFF, ES_PREP, ES_START, ES_RUN, ES_STOP, ES_SAVE };
static volatile LONG g_state = ES_OFF;
static HANDLE g_proc = NULL;
static HANDLE g_job = NULL;
static volatile LONG g_stopReq = 0;
static bool g_quitAfterStop = false, g_restartAfterStop = false;
static DWORD g_bootTick = 0;
static wstr g_status;      /* short text for the OLED when powered off */
static CRITICAL_SECTION g_statusLock;

static void set_status(const wstr &s)
{
    EnterCriticalSection(&g_statusLock);
    g_status = s;
    LeaveCriticalSection(&g_statusLock);
    PostMessageW(g_hwnd, WM_APP_STATE, 0, 0);
}
static wstr get_status()
{
    EnterCriticalSection(&g_statusLock);
    wstr s = g_status;
    LeaveCriticalSection(&g_statusLock);
    return s;
}

static void set_state(EmuState s)
{
    InterlockedExchange(&g_state, s);
    PostMessageW(g_hwnd, WM_APP_STATE, 0, 0);
}

static void post_error(const wstr &title, const wstr &text)
{
    wstr *p = new wstr(title + L"\n" + text);
    PostMessageW(g_hwnd, WM_APP_ERROR, 0, (LPARAM)p);
}

static uint64_t folder_bytes(const wstr &dir)
{
    uint64_t total = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            total += folder_bytes(path_join(dir, fd.cFileName));
        else
            total += ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return total;
}

static bool folder_changed_since(const wstr &dir, const FILETIME &t)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool changed = false;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (CompareFileTime(&fd.ftLastWriteTime, &t) > 0) { changed = true; break; }
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            folder_changed_since(path_join(dir, fd.cFileName), t)) { changed = true; break; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return changed;
}

static void delete_tree(const wstr &dir)
{
    std::vector<wchar_t> from(dir.begin(), dir.end());
    from.push_back(0);
    from.push_back(0);
    SHFILEOPSTRUCTW op = {};
    op.wFunc = FO_DELETE;
    op.pFrom = from.data();
    op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}

static wstr temp_name(const wchar_t *prefix, const wchar_t *ext)
{
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    return path_join(tmp, fmt(L"%s%08lx%04lx%s", prefix, GetTickCount(), GetCurrentProcessId() & 0xffff, ext));
}

/* Builds a FAT32 image of the SD folder. Returns image path or empty. */
static wstr sd_build_image(const wstr &folder, HANDLE log, wstr &err)
{
    wstr mkfs = path_join(g_emuDir, L"mkfs.fat.exe");
    wstr mcopy = path_join(g_emuDir, L"mcopy.exe");
    if (!file_exists(mkfs) || !file_exists(mcopy)) {
        err = L"mkfs.fat.exe / mcopy.exe are missing from the emulator folder.";
        return L"";
    }
    uint64_t bytes = folder_bytes(folder);
    uint64_t need = (bytes / 1024 * 13 / 10) / 1024 + 64;
    uint64_t mib = 4096;
    while (mib < need) mib *= 2;

    wstr img = temp_name(L"deluge-sd-", L".img");
    HANDLE h = CreateFileW(img.c_str(), GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { err = L"Could not create the SD image in the temp folder."; return L""; }
    DWORD br;
    DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &br, NULL);
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)(mib * 1024 * 1024);
    bool ok = SetFilePointerEx(h, li, NULL, FILE_BEGIN) && SetEndOfFile(h);
    CloseHandle(h);
    if (!ok) { DeleteFileW(img.c_str()); err = L"Not enough disk space for the SD image."; return L""; }

    if (run_hidden(mkfs, { L"-F", L"32", L"-S", L"512", L"-s", L"64", L"-n", L"DELUGE", img },
                   g_emuDir, log) != 0) {
        DeleteFileW(img.c_str());
        err = L"mkfs.fat failed (see logs\\emulator.log).";
        return L"";
    }
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW(path_join(folder, L"*").c_str(), &fd);
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            if (!_wcsicmp(fd.cFileName, L"desktop.ini") || !_wcsicmp(fd.cFileName, L"Thumbs.db")) continue;
            if (run_hidden(mcopy, { L"-i", img, L"-s", L"-Q", L"-o", path_join(folder, fd.cFileName), L"::/" },
                           g_emuDir, log) != 0) {
                FindClose(fh);
                DeleteFileW(img.c_str());
                err = fmt(L"Copying %s to the SD image failed (see logs\\emulator.log).", fd.cFileName);
                return L"";
            }
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
    }
    return img;
}

static void sd_write_back(const wstr &img, const wstr &folder, const FILETIME &snap, HANDLE log)
{
    wstr mcopy = path_join(g_emuDir, L"mcopy.exe");
    wstr out = temp_name(L"deluge-sdout-", L"");
    mkdirs(out);
    int rc = run_hidden(mcopy, { L"-i", img, L"-s", L"-n", L"-m", L"::/*", out }, g_emuDir, log);
    /* Mirror (with deletions) only when extraction worked and the folder was
       not touched on the host while the emulator ran; otherwise merge. */
    bool mirror = rc == 0 && !folder_changed_since(folder, snap);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    run_hidden(path_join(sys, L"robocopy.exe"),
               { out, folder, mirror ? L"/MIR" : L"/E", L"/XF", L"._*", L".DS_Store",
                 L"/XD", L"__MACOSX", L"/NJH", L"/NJS", L"/NDL", L"/NP", L"/NFL", L"/R:1", L"/W:1" },
               L"", log);
    delete_tree(out);
}

struct LaunchCfg {
    wstr fw, sd;
    Settings s;
};

static DWORD WINAPI emu_thread(LPVOID param)
{
    LaunchCfg *cfg = (LaunchCfg *)param;
    wstr logPath = path_join(g_logDir, L"emulator.log");
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE log = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (log == INVALID_HANDLE_VALUE) log = NULL;
    auto logln = [&](const wstr &w) {
        if (!log) return;
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, NULL, 0, NULL, NULL);
        std::string u(n, 0);
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &u[0], n, NULL, NULL);
        u.resize(n - 1);
        u += "\r\n";
        DWORD wr;
        WriteFile(log, u.data(), (DWORD)u.size(), &wr, NULL);
    };

    wstr qemu = path_join(g_emuDir, L"qemu-system-arm.exe");
    wstr img;
    FILETIME snap = {};
    bool earlyFail = false;
    bool started = false;

    if (!file_exists(qemu)) {
        post_error(L"Emulator not found",
                   L"qemu-system-arm.exe is missing from the 'emulator' folder next to deluge.exe.\n"
                   L"Re-extract the full deluge package.");
        goto done;
    }

    /* The core's SDL2.dll is sdl2-compat, which needs SDL3.dll beside it. */
    if (file_exists(path_join(g_emuDir, L"SDL2.dll")) && !file_exists(path_join(g_emuDir, L"SDL3.dll"))) {
        post_error(L"SDL3.dll is missing",
                   L"The emulator needs SDL3.dll in the 'emulator' folder (its SDL2.dll is a\n"
                   L"compatibility layer over SDL3). Download SDL3-<version>-win32-x64.zip from\n"
                   L"https://github.com/libsdl-org/SDL/releases and copy SDL3.dll into\n" + g_emuDir);
        goto done;
    }

    /* SD card. */
    if (!cfg->sd.empty()) {
        set_state(ES_PREP);
        set_status(L"PREPARING SD CARD");
        mkdirs(cfg->sd);
        GetSystemTimeAsFileTime(&snap);
        wstr err;
        img = sd_build_image(cfg->sd, log, err);
        if (img.empty()) {
            post_error(L"SD card", err);
            goto done;
        }
        logln(L"[deluge] SD image " + img + L" from " + cfg->sd);
    }
    if (g_stopReq) goto cleanup;

    {
        set_state(ES_START);
        set_status(L"BOOTING");
        g_vncPort = free_port(5990, 6090);
        g_qmpPort = free_port(g_vncPort + 1, 6190);
        if (!g_vncPort || !g_qmpPort) {
            post_error(L"Network", L"No free local port for the emulator connection.");
            goto cleanup;
        }
        /* Audio backends to try. "auto": SDL (WASAPI, follows the Windows
           default output device, no capture needed) -> DirectSound -> silent.
           QEMU's dsound backend refuses to start when no recording device
           exists, so it is not first. */
        std::vector<wstr> backends;
        wstr pref = cfg->s.audio.empty() ? L"auto" : cfg->s.audio;
        if (pref == L"auto") backends = { L"sdl", L"dsound", L"none" };
        else if (pref == L"none") backends = { L"none" };
        else backends = { pref, pref == L"sdl" ? L"dsound" : L"sdl", L"none" };
        for (size_t bi = 0; bi < backends.size(); bi++) {
            wstr audio = backends[bi];
            LARGE_INTEGER zero = {}, before = {};
            if (log) SetFilePointerEx(log, zero, &before, FILE_CURRENT);
            wstr black = path_join(g_exeDir, L"assets\\panel_black.png");
            wstr cmd;
            append_arg(cmd, qemu);
            std::vector<wstr> a = { L"-M", L"deluge", L"-kernel", cfg->fw,
                                    L"-display", L"none",
                                    L"-vnc", fmt(L"127.0.0.1:%d", g_vncPort - 5900),
                                    L"-qmp", fmt(L"tcp:127.0.0.1:%d,server=on,wait=off", g_qmpPort),
                                    L"-monitor", L"none",
                                    /* Only the panel console may exist, so VNC shows it. */
                                    L"-global", L"deluge-oled.standalone-ui=off",
                                    L"-global", L"deluge-padgrid.standalone-ui=off",
                                    L"-global", L"deluge-skin.inverse=on",
                                    L"-global", L"deluge-skin.refresh-ms=16" };
            if (file_exists(black)) { a.push_back(L"-global"); a.push_back(L"deluge-skin.image=" + black); }
            /* QEMU's VNC server needs a keymap file at start-up; the delugemu
               bundle ships none, so add our data dir holding keymaps/en-us. */
            wstr qdata = path_join(g_exeDir, L"assets\\qemu");
            if (dir_exists(qdata)) { a.push_back(L"-L"); a.push_back(qdata); }
            if (cfg->s.midi && !cfg->s.midiSpec.empty()) { a.push_back(L"-serial"); a.push_back(cfg->s.midiSpec); }
            else { a.push_back(L"-serial"); a.push_back(L"null"); }
            if (audio == L"none") {
                a.push_back(L"-audiodev"); a.push_back(L"none,id=deluge0");
            } else {
                a.push_back(L"-audiodev");
                a.push_back(fmt(L"%s,id=deluge0,out.buffer-length=%d", audio.c_str(), cfg->s.lowLatency ? 40000 : 80000));
            }
            a.push_back(L"-global"); a.push_back(L"rza1l-ssif.audiodev=deluge0");
            a.push_back(L"-global"); a.push_back(L"rza1l-ssif.tx-render-head-auto=on");
            if (cfg->s.lowLatency) { a.push_back(L"-global"); a.push_back(L"rza1l-ssif.prime-ms=5"); }
            if (cfg->s.stableClock) { a.push_back(L"-icount"); a.push_back(L"shift=auto,sleep=on"); }
            if (!img.empty()) { a.push_back(L"-drive"); a.push_back(L"if=sd,format=raw,file=" + img); }
            for (auto &x : a) append_arg(cmd, x);
            logln(L"[deluge] " + cmd);
            if (log) SetFilePointerEx(log, zero, &before, FILE_CURRENT); /* scan only QEMU output */

            SetEnvironmentVariableW(L"DELUGEMU_SD_FOLDER", cfg->sd.c_str());
            SetEnvironmentVariableW(L"DELUGEMU_FW_FOLDER", dir_name(cfg->fw).c_str());

            STARTUPINFOW si = { sizeof(si) };
            si.dwFlags = STARTF_USESHOWWINDOW | (log ? STARTF_USESTDHANDLES : 0);
            si.wShowWindow = SW_HIDE;
            si.hStdOutput = log;
            si.hStdError = log;
            PROCESS_INFORMATION pi = {};
            std::vector<wchar_t> buf(cmd.begin(), cmd.end());
            buf.push_back(0);
            if (!CreateProcessW(qemu.c_str(), buf.data(), NULL, NULL, log ? TRUE : FALSE,
                                CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, g_emuDir.c_str(), &si, &pi)) {
                post_error(L"Emulator", fmt(L"Could not start qemu-system-arm.exe (error %lu).", GetLastError()));
                goto cleanup;
            }
            started = true;
            if (g_job) AssignProcessToJobObject(g_job, pi.hProcess);
            ResumeThread(pi.hThread);
            CloseHandle(pi.hThread);
            g_proc = pi.hProcess;
            g_bootTick = GetTickCount();

            /* Connect VNC, run session; reconnect while the process lives. */
            while (WaitForSingleObject(g_proc, 0) == WAIT_TIMEOUT) {
                SOCKET s = tcp_connect(g_vncPort);
                if (s == INVALID_SOCKET) { Sleep(150); continue; }
                set_state(ES_RUN);
                vnc_session(s);
                closesocket(s);
                Sleep(100);
            }
            DWORD code = 0;
            GetExitCodeProcess(g_proc, &code);
            DWORD ran = GetTickCount() - g_bootTick;
            CloseHandle(g_proc);
            g_proc = NULL;
            logln(fmt(L"[deluge] emulator exited with code %lu after %lu ms", code, ran));
            bool audioFail = false;
            if (code != 0 && !g_stopReq && ran < 15000 && log && bi + 1 < backends.size()) {
                /* Did this attempt die on its audio device? */
                LARGE_INTEGER after = {};
                SetFilePointerEx(log, zero, &after, FILE_CURRENT);
                FILE *lf = _wfopen(logPath.c_str(), L"rb");
                if (lf) {
                    long n = (long)(after.QuadPart - before.QuadPart);
                    if (n > 0 && n < 65536) {
                        std::string t((size_t)n, 0);
                        _fseeki64(lf, before.QuadPart, SEEK_SET);
                        t.resize(fread(&t[0], 1, (size_t)n, lf));
                        for (auto &ch : t) ch = (char)tolower((unsigned char)ch);
                        const char *keys[] = { "audiodev", "directsound", "dsound", "sdl", "audio", "wasapi" };
                        for (auto k : keys) if (t.find(k) != std::string::npos) audioFail = true;
                    }
                    fclose(lf);
                }
            }
            if (audioFail) {
                logln(L"[deluge] audio backend '" + audio + L"' failed; trying '" + backends[bi + 1] + L"'");
                if (backends[bi + 1] == L"none")
                    post_error(L"No sound device",
                               L"No audio output could be opened (tried SDL/WASAPI and DirectSound).\n"
                               L"The Deluge will run silently. Check Windows sound settings, then power\n"
                               L"off and on again. Details are in logs\\emulator.log.");
                started = false;
                continue;
            }
            if (code != 0 && !g_stopReq && ran < 15000) earlyFail = true;
            if (code == 0 || g_stopReq || ran >= 15000) logln(L"[deluge] audio backend: " + audio);
            break;
        }
    }

cleanup:
    if (!img.empty()) {
        if (cfg->s.writeBack && started && !earlyFail) {
            set_state(ES_SAVE);
            set_status(L"SAVING SD CARD");
            sd_write_back(img, cfg->sd, snap, log);
        }
        DeleteFileW(img.c_str());
    }
    if (earlyFail) {
        /* Show the tail of the log. */
        if (log) FlushFileBuffers(log);
        wstr tail;
        FILE *f = _wfopen(logPath.c_str(), L"rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            long from = n > 1200 ? n - 1200 : 0;
            fseek(f, from, SEEK_SET);
            std::string s(n - from, 0);
            fread(&s[0], 1, s.size(), f);
            fclose(f);
            for (char c : s) tail += (wchar_t)(unsigned char)c;
        }
        post_error(L"The emulator stopped", L"It exited during start-up. Last log lines:\n\n" + tail);
    }
done:
    if (log) CloseHandle(log);
    EnterCriticalSection(&g_fbLock);
    g_fbW = g_fbH = 0;
    g_fb.clear();
    LeaveCriticalSection(&g_fbLock);
    g_view.have = false;
    set_status(L"");
    set_state(ES_OFF);
    delete cfg;
    return 0;
}

static FwInfo g_fwInfo;

static void emu_start()
{
    if (g_state != ES_OFF) return;
    g_fwInfo = fw_inspect(g_set.firmware);
    if (!g_fwInfo.valid) {
        set_status(g_fwInfo.problem.empty() ? L"NO FIRMWARE" : g_fwInfo.problem);
        return;
    }
    g_stopReq = 0;
    LaunchCfg *cfg = new LaunchCfg;
    cfg->fw = g_set.firmware;
    cfg->sd = strip_trailing_slash(g_set.sdFolder);
    cfg->s = g_set;
    set_state(ES_PREP);
    HANDLE t = CreateThread(NULL, 0, emu_thread, cfg, 0, NULL);
    if (t) CloseHandle(t);
}

static DWORD WINAPI stop_thread(LPVOID)
{
    HANDLE p = g_proc;
    if (g_qmpPort) qmp_quit(g_qmpPort);
    for (int i = 0; i < 40 && g_proc == p && p; i++) Sleep(100);
    if (g_proc == p && p) TerminateProcess(p, 0);
    return 0;
}

static void emu_stop()
{
    if (g_state == ES_OFF || g_stopReq) return;
    g_stopReq = 1;
    set_state(ES_STOP);
    set_status(L"POWERING OFF");
    HANDLE t = CreateThread(NULL, 0, stop_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

/* ------------------------------------------------------------------------ */
/* Factory SD card download                                                  */
/* ------------------------------------------------------------------------ */

static volatile LONG g_downloading = 0;

static DWORD WINAPI download_thread(LPVOID param)
{
    wstr *dest = (wstr *)param;
    const wchar_t *url = L"https://synthstrom-audible-deluge.s3.us-east-2.amazonaws.com/"
                         L"Deluge+OLED+V4p1p0+factory+card+contents.zip";
    wstr zip = temp_name(L"deluge-factory-", L".zip");
    wstr out = temp_name(L"deluge-factory-", L"");
    bool ok = false;
    wstr err;
    set_status(L"DOWNLOADING CARD");
    if (URLDownloadToFileW(NULL, url, zip.c_str(), 0, NULL) == S_OK) {
        set_status(L"UNPACKING CARD");
        mkdirs(out);
        wchar_t sys[MAX_PATH];
        GetSystemDirectoryW(sys, MAX_PATH);
        if (run_hidden(path_join(sys, L"tar.exe"), { L"-xf", zip, L"-C", out }, L"", NULL) == 0) {
            /* If the zip holds a single top folder, use its contents. */
            wstr root = out;
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW(path_join(out, L"*").c_str(), &fd);
            int dirs = 0, files = 0;
            wstr onlyDir;
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") ||
                        !wcscmp(fd.cFileName, L"__MACOSX")) continue;
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { dirs++; onlyDir = fd.cFileName; }
                    else files++;
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
            if (dirs == 1 && files == 0) {
                wstr cand = path_join(out, onlyDir);
                wstr u = upper(onlyDir);
                if (u != L"SONGS" && u != L"KITS" && u != L"SYNTHS" && u != L"SAMPLES") root = cand;
            }
            set_status(L"COPYING CARD");
            mkdirs(*dest);
            int rc = run_hidden(path_join(sys, L"robocopy.exe"),
                                { root, *dest, L"/E", L"/XD", L"__MACOSX", L"/XF", L"._*", L".DS_Store",
                                  L"/NJH", L"/NJS", L"/NDL", L"/NP", L"/NFL" }, L"", NULL);
            ok = rc >= 0 && rc < 8;
            if (!ok) err = L"Copying the card contents failed.";
        } else {
            err = L"Unpacking failed (needs Windows 10 1803 or newer for tar.exe).";
        }
    } else {
        err = L"Download failed. Check your internet connection.";
    }
    DeleteFileW(zip.c_str());
    delete_tree(out);
    set_status(ok ? L"CARD READY" : L"");
    if (!ok) post_error(L"Factory SD card", err);
    InterlockedExchange(&g_downloading, 0);
    PostMessageW(g_hwnd, WM_APP_DLDONE, ok, 0);
    delete dest;
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Rendering                                                                 */
/* ------------------------------------------------------------------------ */

/* Palette. */
static const Color C_PANEL(255, 220, 216, 207);
static const Color C_FRAME(255, 182, 176, 166);
static const Color C_TEXT(255, 46, 46, 46);
static const Color C_TEXT2(255, 92, 90, 86);
static const Color C_ORANGE(255, 228, 92, 30);
static const Color C_ORANGE_LIT(255, 255, 112, 34);
static const Color C_KEY_TOP(255, 60, 61, 64);
static const Color C_KEY_BOT(255, 33, 34, 36);
static const Color C_AMBER(255, 255, 172, 60);

static int g_W = 1, g_H = 1;
static float g_s = 1, g_ox = 0, g_oy = 0;
static HDC g_bgDC = NULL, g_backDC = NULL;
static HBITMAP g_bgBmp = NULL, g_backBmp = NULL;
static bool g_bgDirty = true;
static wstr g_fontUI = L"Segoe UI", g_fontMono = L"Consolas";

/* Interaction state. */
static int g_hover = -1;           /* control index, or 1000+pad, or 2000+bar button */
static int g_pressCtl = -1;        /* held control (button/encoder push) */
static int g_pressPad = -1;        /* held pad index col*8+row */
static int g_padHover = -1;
static bool g_rdrag = false;
static int g_rdragCtl = -1;
static float g_rdragAcc = 0;
static int g_rdragY = 0;
static bool g_overlaySetup = false;
static wstr g_msgTitle, g_msgText;
static bool g_overlayMsg = false;
static std::vector<wstr> g_fwFiles;

static void to_logical(int sx, int sy, float *lx, float *ly)
{
    *lx = (sx - g_ox) / g_s;
    *ly = (sy - g_oy) / g_s;
}

static void path_round_rect(GraphicsPath &p, float x, float y, float w, float h, float r)
{
    float d = r * 2;
    p.AddArc(x, y, d, d, 180, 90);
    p.AddArc(x + w - d, y, d, d, 270, 90);
    p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    p.AddArc(x, y + h - d, d, d, 90, 90);
    p.CloseFigure();
}

static void fill_round(Graphics &g, const Brush &b, float x, float y, float w, float h, float r)
{
    GraphicsPath p;
    path_round_rect(p, x, y, w, h, r);
    g.FillPath(&b, &p);
}

static void stroke_round(Graphics &g, const Pen &pen, float x, float y, float w, float h, float r)
{
    GraphicsPath p;
    path_round_rect(p, x, y, w, h, r);
    g.DrawPath(&pen, &p);
}

static Font *mkfont(const wstr &fam, float px, int style)
{
    Font *f = new Font(fam.c_str(), px, style, UnitPixel);
    if (f->GetLastStatus() != Ok) {
        delete f;
        f = new Font(L"Arial", px, style, UnitPixel);
    }
    return f;
}

static void text(Graphics &g, const wchar_t *s, float x, float y, float w, float h, Font *f,
                 const Color &c, StringAlignment ha = StringAlignmentCenter,
                 StringAlignment va = StringAlignmentCenter)
{
    if (!s) return;
    StringFormat sf;
    sf.SetAlignment(ha);
    sf.SetLineAlignment(va);
    sf.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
    SolidBrush b(c);
    RectF rc(x, y, w, h);
    g.DrawString(s, -1, f, rc, &sf, &b);
}

static void draw_panel_texture(Graphics &g, int W, int H)
{
    SolidBrush base(C_PANEL);
    g.FillRectangle(&base, 0, 0, W, H);
    /* Brushed finish: faint horizontal streaks. */
    uint32_t seed = 12345;
    auto rnd = [&]() { seed = seed * 1103515245u + 12345u; return (seed >> 16) & 0x7fff; };
    for (int y = 0; y < H; y++) {
        int x = 0;
        while (x < W) {
            int len = 40 + rnd() % 400;
            int a = (int)(rnd() % 11);
            bool light = rnd() & 1;
            if (a > 2) {
                Pen pen(light ? Color((BYTE)a, 255, 255, 255) : Color((BYTE)a, 90, 80, 60), 1.0f);
                g.DrawLine(&pen, x, y, x + len, y);
            }
            x += len + rnd() % 60;
        }
    }
}

static void draw_frame(Graphics &g, float x0, float y0, float x1, float y1, const wchar_t *title,
                       bool legend, Font *ft)
{
    SolidBrush fill(Color(28, 255, 255, 255));
    fill_round(g, fill, x0, y0, x1 - x0, y1 - y0, 14);
    Pen pen(C_FRAME, 2.0f);
    stroke_round(g, pen, x0, y0, x1 - x0, y1 - y0, 14);
    if (title) {
        if (legend) {
            RectF bb;
            g.MeasureString(title, -1, ft, PointF(0, 0), &bb);
            float tx = x0 + 34;
            SolidBrush pb(C_PANEL);
            g.FillRectangle(&pb, tx - 10, y0 - 3, bb.Width + 20, 6.0f);
            text(g, title, tx, y0 - 16, bb.Width, 32, ft, C_TEXT, StringAlignmentNear);
        } else {
            text(g, title, x0, y0 + 8, x1 - x0, 30, ft, C_TEXT);
        }
    }
}

static void draw_key_body(Graphics &g, float cx, float cy, float w, float h, bool pressed)
{
    float x = cx - w / 2, y = cy - h / 2 + (pressed ? 1.5f : 0);
    SolidBrush sh(Color(60, 40, 32, 20));
    if (!pressed) fill_round(g, sh, x + 1, y + 3, w, h, 7);
    LinearGradientBrush body(PointF(0, y), PointF(0, y + h),
                             pressed ? C_KEY_BOT : C_KEY_TOP, pressed ? C_KEY_TOP : C_KEY_BOT);
    fill_round(g, body, x, y, w, h, 7);
    Pen hl(Color(70, 255, 255, 255), 1.0f);
    g.DrawLine(&hl, x + 6, y + 1.5f, x + w - 6, y + 1.5f);
    Pen edge(Color(255, 20, 20, 21), 1.2f);
    stroke_round(g, edge, x, y, w, h, 7);
}

static void draw_knob_body(Graphics &g, float cx, float cy, float r, bool ticks)
{
    if (ticks) {
        SolidBrush dot(Color(255, 70, 68, 64));
        for (int i = 0; i <= 10; i++) {
            float a = (float)((135 + i * 27) * M_PI / 180.0);
            float rx = cx + cosf(a) * (r + 15), ry = cy + sinf(a) * (r + 15);
            g.FillEllipse(&dot, rx - 2.6f, ry - 2.6f, 5.2f, 5.2f);
        }
    }
    SolidBrush sh(Color(70, 40, 30, 20));
    g.FillEllipse(&sh, cx - r + 2, cy - r + 5, r * 2, r * 2);
    SolidBrush ring(Color(255, 22, 22, 23));
    g.FillEllipse(&ring, cx - r, cy - r, r * 2, r * 2);
    float ri = r * 0.84f;
    LinearGradientBrush cap(PointF(cx - ri, cy - ri), PointF(cx + ri, cy + ri),
                            Color(255, 74, 75, 78), Color(255, 18, 18, 19));
    g.FillEllipse(&cap, cx - ri, cy - ri, ri * 2, ri * 2);
    Pen grip(Color(40, 255, 255, 255), 1.0f);
    for (int i = 0; i < 36; i++) {
        float a = (float)(i * 10 * M_PI / 180.0);
        g.DrawLine(&grip, cx + cosf(a) * ri * 0.92f, cy + sinf(a) * ri * 0.92f,
                   cx + cosf(a) * r * 0.99f, cy + sinf(a) * r * 0.99f);
    }
}

static void build_background()
{
    HDC wdc = GetDC(g_hwnd);
    if (g_bgDC) { DeleteDC(g_bgDC); DeleteObject(g_bgBmp); }
    if (g_backDC) { DeleteDC(g_backDC); DeleteObject(g_backBmp); }
    g_bgDC = CreateCompatibleDC(wdc);
    g_bgBmp = CreateCompatibleBitmap(wdc, g_W, g_H);
    SelectObject(g_bgDC, g_bgBmp);
    g_backDC = CreateCompatibleDC(wdc);
    g_backBmp = CreateCompatibleBitmap(wdc, g_W, g_H);
    SelectObject(g_backDC, g_backBmp);
    ReleaseDC(g_hwnd, wdc);

    Graphics g(g_bgDC);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    draw_panel_texture(g, g_W, g_H);
    g.TranslateTransform(g_ox, g_oy);
    g.ScaleTransform(g_s, g_s);

    Font *fTitle = mkfont(g_fontUI, 22, FontStyleBold);
    Font *fLab = mkfont(g_fontUI, 17, FontStyleBold);
    Font *fKey = mkfont(g_fontUI, 14, FontStyleBold);
    Font *fKey2 = mkfont(g_fontUI, 12, FontStyleBold);
    Font *fHint = mkfont(g_fontUI, 14, FontStyleBold);

    /* Section frames. */
    draw_frame(g, 14, 88, 998, 570, L"PARAMETERS", false, fTitle);
    draw_frame(g, 1008, 88, 1586, 570, L"DISPLAY", false, fTitle);
    draw_frame(g, 1596, 88, 1935, 570, L"TEMPO", false, fTitle);
    draw_frame(g, 1945, 88, 2256, 570, L"TRANSPORT", false, fTitle);
    draw_frame(g, 14, 580, 1990, 1540, NULL, false, fTitle);
    draw_frame(g, 2004, 580, 2256, 1540, NULL, false, fTitle);

    /* OLED bezel. */
    {
        SolidBrush sh(Color(70, 40, 30, 20));
        fill_round(g, sh, OLED_BX0 + 2, OLED_BY0 + 5, OLED_BX1 - OLED_BX0, OLED_BY1 - OLED_BY0, 10);
        LinearGradientBrush bz(PointF(0, OLED_BY0), PointF(0, OLED_BY1),
                               Color(255, 32, 32, 34), Color(255, 14, 14, 15));
        fill_round(g, bz, OLED_BX0, OLED_BY0, OLED_BX1 - OLED_BX0, OLED_BY1 - OLED_BY0, 10);
        Pen pe(Color(255, 8, 8, 8), 2.0f);
        stroke_round(g, pe, OLED_BX0, OLED_BY0, OLED_BX1 - OLED_BX0, OLED_BY1 - OLED_BY0, 10);
        Pen line(Color(90, 228, 92, 30), 1.5f);
        line.SetDashStyle(DashStyleDot);
        g.DrawLine(&line, OLED_BX0 + 14.0f, OLED_BY1 - 14.0f, OLED_BX1 - 14.0f, OLED_BY1 - 14.0f);
    }

    /* Static parts of controls. */
    for (int i = 0; i < NCTL; i++) {
        Ctl &c = g_ctl[i];
        if (c.kind == K_BTN) {
            draw_key_body(g, (float)c.cx, (float)c.cy, BTN_W, BTN_H, false);
            Font *f = (c.l2 || wcslen(c.l1) > 5) ? fKey2 : fKey;
            if (c.l2) {
                text(g, c.l1, c.cx - 40.0f, c.cy - 19.0f, 80, 14, f, Color(255, 236, 236, 236));
                text(g, c.l2, c.cx - 40.0f, c.cy - 6.0f, 80, 14, f, Color(255, 236, 236, 236));
            } else {
                text(g, c.l1, c.cx - 40.0f, c.cy - 16.0f, 80, 20, f, Color(255, 236, 236, 236));
            }
            if (g_set.hints && c.hint)
                text(g, c.hint, c.cx - 50.0f, c.cy + BTN_H / 2 + 3.0f, 100, 18, fHint, C_ORANGE);
        } else {
            float r = (float)ctl_radius(c);
            draw_knob_body(g, (float)c.cx, (float)c.cy, r, c.kind != K_ENC);
            float ly = c.cy + r + (c.kind == K_ENC ? 6.0f : 20.0f);
            if (c.kind == K_MASTER) ly += 14;
            text(g, c.l1, c.cx - 90.0f, ly, 180, 22, fLab, C_TEXT);
            if (g_set.hints && c.hint)
                text(g, c.hint, c.cx - 110.0f, ly + 21, 220, 18, fHint, C_ORANGE);
        }
    }

    /* Bottom bar. */
    {
        Font *fBrand = mkfont(g_fontUI, 96, FontStyleBold);
        Font *fSub = mkfont(g_fontUI, 19, FontStyleBold);
        Font *fByte = mkfont(g_fontMono, 46, FontStyleRegular);
        text(g, L"deluge", 30, 1556, 420, 150, fBrand, Color(255, 42, 42, 42), StringAlignmentNear);
        Pen div(Color(255, 60, 60, 60), 3.0f);
        g.DrawLine(&div, 430, 1590, 430, 1680);
        text(g, L"GROOVEBOX \x00B7 SEQUENCER", 456, 1596, 400, 30, fSub, C_TEXT, StringAlignmentNear);
        text(g, L"SYNTH \x00B7 SAMPLER", 456, 1630, 400, 30, fSub, C_TEXT, StringAlignmentNear);
        g.DrawLine(&div, 760, 1590, 760, 1680);
        text(g, L"EMULATED DESKTOP", 786, 1596, 300, 30, fSub, C_TEXT, StringAlignmentNear);
        SolidBrush byteBg(Color(255, 34, 34, 36));
        fill_round(g, byteBg, 1052, 1586, 220, 98, 10);
        text(g, L"[byte]", 1052, 1586, 220, 98, fByte, Color(255, 226, 222, 214));
        delete fBrand; delete fSub; delete fByte;
    }

    delete fTitle; delete fLab; delete fKey; delete fKey2; delete fHint;
    g_bgDirty = false;
}

/* Bottom bar buttons: 0 '<', 1 '>', 2 POWER, 3 SD, 4 LOAD, 5 SETUP. */
struct BarBtn { float x, y, w, h; const wchar_t *label; };
static BarBtn g_bar[] = {
    { 1290, 1594, 70, 82, L"<" },
    { 1790, 1594, 70, 82, L">" },
    { 1876, 1594, 108, 82, L"POWER" },
    { 1992, 1594, 80, 82, L"SD" },
    { 2080, 1594, 84, 82, L"LOAD" },
    { 2172, 1594, 90, 82, L"SETUP" },
};
static const int NBAR = 6;

/* Mute a pad colour into the panel palette. */
static Color pad_colour(uint32_t p)
{
    float r = ((p >> 16) & 255) / 255.f, g = ((p >> 8) & 255) / 255.f, b = (p & 255) / 255.f;
    if (g_set.padNatural) return Color(255, (BYTE)(r * 255), (BYTE)(g * 255), (BYTE)(b * 255));
    float mx = fmaxf(r, fmaxf(g, b)), mn = fminf(r, fminf(g, b));
    float v = mx, s = mx > 0 ? (mx - mn) / mx : 0, h = 0;
    if (mx > mn) {
        float d = mx - mn;
        if (mx == r) h = fmodf((g - b) / d, 6.f);
        else if (mx == g) h = (b - r) / d + 2;
        else h = (r - g) / d + 4;
        h *= 60;
        if (h < 0) h += 360;
    }
    s = s * 0.42f;
    v = 0.46f + 0.40f * v;
    float c = v * s, x = c * (1 - fabsf(fmodf(h / 60, 2) - 1)), m = v - c;
    float rr, gg, bb;
    if (h < 60) { rr = c; gg = x; bb = 0; }
    else if (h < 120) { rr = x; gg = c; bb = 0; }
    else if (h < 180) { rr = 0; gg = c; bb = x; }
    else if (h < 240) { rr = 0; gg = x; bb = c; }
    else if (h < 300) { rr = x; gg = 0; bb = c; }
    else { rr = c; gg = 0; bb = x; }
    rr += m; gg += m; bb += m;
    /* A touch of the panel's warmth. */
    rr = rr * 0.88f + 0.12f * (220 / 255.f);
    gg = gg * 0.88f + 0.12f * (216 / 255.f);
    bb = bb * 0.88f + 0.12f * (207 / 255.f);
    return Color(255, (BYTE)(fclamp(rr, 0, 1) * 255), (BYTE)(fclamp(gg, 0, 1) * 255), (BYTE)(fclamp(bb, 0, 1) * 255));
}

static void draw_pad(Graphics &g, int col, int row, uint32_t rgb, bool hover, bool pressed)
{
    int cx, cy;
    pad_center(col, row, &cx, &cy);
    float half = PAD_SIZE / 2.f;
    float x = cx - half, y = cy - half + (pressed ? 2.f : 0);
    bool lit = maxc(rgb) > 28;
    SolidBrush sh(Color(70, 50, 40, 25));
    if (!pressed) fill_round(g, sh, x + 1, y + 4, PAD_SIZE, PAD_SIZE, 9);
    Color face = lit ? pad_colour(rgb) : Color(255, 205, 201, 192);
    Color top(255, (BYTE)imin(255, face.GetR() + 22), (BYTE)imin(255, face.GetG() + 22), (BYTE)imin(255, face.GetB() + 22));
    Color bot(255, (BYTE)imax(0, face.GetR() - 18), (BYTE)imax(0, face.GetG() - 18), (BYTE)imax(0, face.GetB() - 18));
    LinearGradientBrush br(PointF(0, y), PointF(0, y + PAD_SIZE), top, bot);
    fill_round(g, br, x, y, PAD_SIZE, PAD_SIZE, 9);
    Pen rim(Color(255, (BYTE)imax(0, face.GetR() - 55), (BYTE)imax(0, face.GetG() - 55), (BYTE)imax(0, face.GetB() - 55)), 1.6f);
    stroke_round(g, rim, x, y, PAD_SIZE, PAD_SIZE, 9);
    Pen hl(Color(110, 255, 255, 255), 1.5f);
    g.DrawLine(&hl, x + 10, y + 3, x + PAD_SIZE - 10, y + 3);
    if (hover) {
        Pen hv(Color(200, 228, 92, 30), 2.5f);
        stroke_round(g, hv, x - 4, y - 4, PAD_SIZE + 8, PAD_SIZE + 8, 12);
    }
}

/* 128x48 text renderer for messages shown while the emulator is not running. */
static void oled_text(uint8_t out[48][128], const wstr &l1, const wstr &l2, bool invertTitle)
{
    memset(out, 0, 48 * 128);
    HDC dc = CreateCompatibleDC(NULL);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = 128;
    bi.bmiHeader.biHeight = -48;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    HGDIOBJ old = SelectObject(dc, bmp);
    memset(bits, 0, 128 * 48 * 4);
    HFONT f1 = CreateFontW(-11, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, NONANTIALIASED_QUALITY, 0, L"Tahoma");
    HFONT f2 = CreateFontW(-11, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, NONANTIALIASED_QUALITY, 0, L"Tahoma");
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    if (invertTitle) {
        RECT bar = { 0, 0, 128, 13 };
        HBRUSH wb = (HBRUSH)GetStockObject(WHITE_BRUSH);
        FillRect(dc, &bar, wb);
        SetTextColor(dc, RGB(0, 0, 0));
    }
    SelectObject(dc, f1);
    RECT r1 = { 0, 0, 128, 13 };
    DrawTextW(dc, l1.c_str(), -1, &r1, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SetTextColor(dc, RGB(255, 255, 255));
    SelectObject(dc, f2);
    RECT r2 = { 2, 16, 126, 48 };
    DrawTextW(dc, l2.c_str(), -1, &r2, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
    GdiFlush();
    uint32_t *px = (uint32_t *)bits;
    for (int y = 0; y < 48; y++)
        for (int x = 0; x < 128; x++)
            out[y][x] = ((px[y * 128 + x] >> 8) & 255) > 128;
    SelectObject(dc, old);
    DeleteObject(bmp);
    DeleteObject(f1);
    DeleteObject(f2);
    DeleteDC(dc);
}

static void draw_oled(Graphics &g, uint8_t px[48][128])
{
    /* Fit 128x48 into the bezel with a margin. */
    float aw = OLED_BX1 - OLED_BX0 - 36.f, ah = OLED_BY1 - OLED_BY0 - 44.f;
    float k = fminf(aw / 128.f, ah / 48.f);
    float w = 128 * k, h = 48 * k;
    float x0 = (OLED_BX0 + OLED_BX1) / 2.f - w / 2, y0 = OLED_BY0 + 14 + (ah - h) / 2;
    /* Render at device resolution for crisp pixels. */
    int dk = imax(1, (int)floorf(k * g_s));
    int bw = 128 * dk, bh = 48 * dk;
    Bitmap bmp(bw, bh, PixelFormat32bppARGB);
    BitmapData bd;
    Rect rr(0, 0, bw, bh);
    if (bmp.LockBits(&rr, ImageLockModeWrite, PixelFormat32bppARGB, &bd) == Ok) {
        uint32_t on = 0xff000000u | (C_AMBER.GetR() << 16) | (C_AMBER.GetG() << 8) | C_AMBER.GetB();
        uint32_t off = 0xff191510u, gap = 0xff0c0b0au;
        for (int y = 0; y < bh; y++) {
            uint32_t *line = (uint32_t *)((uint8_t *)bd.Scan0 + y * bd.Stride);
            int oy = y / dk;
            bool gy = dk >= 3 && (y % dk) == dk - 1;
            for (int x = 0; x < bw; x++) {
                int ox = x / dk;
                bool gx = dk >= 3 && (x % dk) == dk - 1;
                line[x] = (gx || gy) ? gap : (px[oy][ox] ? on : off);
            }
        }
        bmp.UnlockBits(&bd);
    }
    g.SetInterpolationMode(InterpolationModeNearestNeighbor);
    g.SetPixelOffsetMode(PixelOffsetModeHalf);
    g.DrawImage(&bmp, RectF(x0, y0, w, h));
    g.SetPixelOffsetMode(PixelOffsetModeDefault);
    g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
}

static void draw_overlay_card(Graphics &g, float x, float y, float w, float h)
{
    SolidBrush dim(Color(120, 20, 18, 14));
    g.FillRectangle(&dim, -2000.f, -2000.f, CW + 4000.f, CH + 4000.f);
    SolidBrush sh(Color(90, 0, 0, 0));
    fill_round(g, sh, x + 4, y + 10, w, h, 18);
    SolidBrush card(Color(255, 226, 222, 214));
    fill_round(g, card, x, y, w, h, 18);
    Pen pen(C_FRAME, 2.f);
    stroke_round(g, pen, x, y, w, h, 18);
}

/* Setup overlay rows. */
struct SetupRow { const wchar_t *label; const wchar_t *desc; };
static const SetupRow g_rows[] = {
    { L"LOW LATENCY AUDIO", L"Smaller audio buffer: snappier pads, more risk of crackle" },
    { L"STABLE CLOCK", L"No glitches under load; playback slows down instead" },
    { L"POWER ON AT START", L"Boot the firmware as soon as deluge opens" },
    { L"SAVE SD CHANGES", L"Write songs/presets back to the SD folder on power-off" },
    { L"KEYBOARD HINTS", L"Orange shortcut labels under each control" },
    { L"NATURAL PAD COLOURS", L"Off = muted palette, on = the firmware's original colours" },
    { L"MIDI OVER UDP", L"DIN MIDI on a UDP port (set MidiSpec in deluge.ini)" },
    { L"AUDIO OUTPUT", L"auto = follow Windows default output (SDL/WASAPI, then DirectSound)" },
    { L"GET FACTORY SD CARD", L"Download Synthstrom's factory card into the SD folder" },
    { L"OPEN SD FOLDER", L"" },
    { L"OPEN LOG", L"" },
};
static const int NROWS = sizeof(g_rows) / sizeof(g_rows[0]);
static const float SET_X = 260, SET_Y = 150, SET_W = 1750, SET_H = 1340;

static bool row_state(int i, wstr &val)
{
    switch (i) {
    case 0: return g_set.lowLatency;
    case 1: return g_set.stableClock;
    case 2: return g_set.autoPower;
    case 3: return g_set.writeBack;
    case 4: return g_set.hints;
    case 5: return g_set.padNatural;
    case 6: val = g_set.midiSpec; return g_set.midi;
    case 7: val = upper(g_set.audio); return true;
    default: return false;
    }
}

static void row_rect(int i, float *x, float *y, float *w, float *h)
{
    *x = SET_X + 50;
    *y = SET_Y + 120 + i * 92.f;
    *w = 860;
    *h = 78;
}

static const wchar_t *g_keymap[][2] = {
    { L"Pads", L"click (hold = press); wheel over a knob while holding" },
    { L"Buttons", L"click, or the orange key shown under each" },
    { L"Knobs", L"mouse wheel, or right-drag up/down; click = push" },
    { L"Hold (latch)", L"Alt + click pads/buttons, release Alt to let go" },
    { L"PLAY / RECORD", L"Space / R" },
    { L"SHIFT", L"Shift" },
    { L"BACK / SELECT", L"Backspace / Enter" },
    { L"SELECT knob", L"[  ]" },
    { L"Scroll knobs", L"arrow keys (push: ,  .)" },
    { L"Gold knobs", L"PgUp/PgDn, Home/End (push: /  ')" },
    { L"TEMPO knob", L"-  =  (push: \\)" },
    { L"MOD buttons", L"F1 - F8" },
    { L"Audition pads", L"1 - 8" },
    { L"Volume", L"wheel over VOLUME" },
    { L"Full screen", L"F11" },
    { L"Setup / close", L"Esc" },
    { L"Quit", L"Ctrl+Q" },
};

static void draw_setup(Graphics &g)
{
    draw_overlay_card(g, SET_X, SET_Y, SET_W, SET_H);
    Font *fT = mkfont(g_fontUI, 30, FontStyleBold);
    Font *fL = mkfont(g_fontUI, 20, FontStyleBold);
    Font *fD = mkfont(g_fontUI, 18, FontStyleRegular);
    Font *fM = mkfont(g_fontMono, 17, FontStyleRegular);
    text(g, L"SETUP", SET_X + 50, SET_Y + 36, 600, 50, fT, C_TEXT, StringAlignmentNear);
    text(g, L"KEYBOARD & MOUSE", SET_X + 990, SET_Y + 36, 700, 50, fT, C_TEXT, StringAlignmentNear);
    for (int i = 0; i < NROWS; i++) {
        float x, y, w, h;
        row_rect(i, &x, &y, &w, &h);
        bool hover = g_hover == 3000 + i;
        SolidBrush bg(hover ? Color(255, 214, 209, 200) : Color(255, 220, 216, 207));
        fill_round(g, bg, x, y, w, h, 10);
        wstr val;
        bool on = row_state(i, val);
        bool action = i >= 8;
        /* Key with LED bar. */
        draw_key_body(g, x + 50, y + h / 2, 70, 44, false);
        if (!action || i == 7) {
            SolidBrush led(on ? C_ORANGE_LIT : Color(255, 80, 52, 38));
            fill_round(g, led, x + 26, y + h / 2 + 10, 48, 5, 2);
        }
        text(g, g_rows[i].label, x + 110, y + 8, 700, 30, fL, C_TEXT, StringAlignmentNear);
        text(g, g_rows[i].desc, x + 110, y + 40, 740, 26, fD, C_TEXT2, StringAlignmentNear);
        if (!val.empty()) text(g, val.c_str(), x + w - 330, y + 8, 310, 30, fM, C_ORANGE, StringAlignmentFar);
    }
    for (size_t i = 0; i < sizeof(g_keymap) / sizeof(g_keymap[0]); i++) {
        float y = SET_Y + 120 + i * 50.f;
        text(g, g_keymap[i][0], SET_X + 990, y, 230, 40, fL, C_TEXT, StringAlignmentNear);
        text(g, g_keymap[i][1], SET_X + 1220, y, 500, 40, fD, C_TEXT2, StringAlignmentNear);
    }
    wstr about = L"deluge \x00B7 by byte   |   emulation core: delugemu (QEMU machine model, GPL-2.0-or-later)   |   "
                 L"firmware: " + base_name(g_set.firmware);
    text(g, about.c_str(), SET_X + 50, SET_Y + SET_H - 66, SET_W - 260, 40, fD, C_TEXT2, StringAlignmentNear);
    /* Close key. */
    bool hv = g_hover == 3999;
    draw_key_body(g, SET_X + SET_W - 110, SET_Y + SET_H - 46, 150, 56, false);
    text(g, L"CLOSE", SET_X + SET_W - 185, SET_Y + SET_H - 74, 150, 56, fL, hv ? C_ORANGE_LIT : Color(255, 236, 236, 236));
    delete fT; delete fL; delete fD; delete fM;
}

static void draw_message(Graphics &g)
{
    float w = 1300, h = 760, x = (CW - w) / 2, y = 380;
    draw_overlay_card(g, x, y, w, h);
    Font *fT = mkfont(g_fontUI, 30, FontStyleBold);
    Font *fD = mkfont(g_fontMono, 16, FontStyleRegular);
    Font *fL = mkfont(g_fontUI, 19, FontStyleBold);
    text(g, g_msgTitle.c_str(), x + 50, y + 36, w - 100, 50, fT, C_TEXT, StringAlignmentNear);
    StringFormat sf;
    SolidBrush b(C_TEXT2);
    g.DrawString(g_msgText.c_str(), -1, fD, RectF(x + 50, y + 110, w - 100, h - 220), &sf, &b);
    bool hv = g_hover == 3998;
    draw_key_body(g, x + w - 110, y + h - 56, 150, 56, false);
    text(g, L"OK", x + w - 185, y + h - 84, 150, 56, fL, hv ? C_ORANGE_LIT : Color(255, 236, 236, 236));
    delete fT; delete fD; delete fL;
}

static void render()
{
    if (g_bgDirty || !g_bgDC) build_background();
    BitBlt(g_backDC, 0, 0, g_W, g_H, g_bgDC, 0, 0, SRCCOPY);
    Graphics g(g_backDC);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    g.TranslateTransform(g_ox, g_oy);
    g.ScaleTransform(g_s, g_s);

    bool running = g_state == ES_RUN && g_view.have;
    View &v = g_view;

    /* Pads. */
    for (int c = 0; c < 18; c++)
        for (int r = 0; r < 8; r++) {
            int id = c * 8 + r;
            draw_pad(g, c, r, running ? v.pad[c][r] : 0, g_padHover == id && !g_overlaySetup,
                     g_pressPad == id);
        }

    /* Buttons and knobs. */
    for (int i = 0; i < NCTL; i++) {
        Ctl &c = g_ctl[i];
        bool hov = g_hover == i, prs = g_pressCtl == i;
        if (c.kind == K_BTN) {
            float x = c.cx - BTN_W / 2.f, y = c.cy - BTN_H / 2.f + (prs ? 1.5f : 0);
            bool lit = running && v.led[i];
            if (lit) {
                SolidBrush glow(Color(90, 255, 120, 40));
                fill_round(g, glow, x + 10, y + BTN_H - 13, BTN_W - 20, 11, 5);
            }
            SolidBrush led(lit ? C_ORANGE_LIT : Color(255, 78, 50, 36));
            fill_round(g, led, x + 15, y + BTN_H - 10, BTN_W - 30, 4.5f, 2);
            if (prs) {
                SolidBrush d(Color(70, 0, 0, 0));
                fill_round(g, d, x, y, BTN_W, BTN_H, 7);
            } else if (hov) {
                Pen hp(Color(220, 228, 92, 30), 2.f);
                stroke_round(g, hp, x - 3, y - 3, BTN_W + 6, BTN_H + 6, 9);
            }
        } else {
            float r = (float)ctl_radius(c);
            float ri = r * 0.84f;
            /* Indicator line. */
            float a = (float)((c.angle - 90) * M_PI / 180.0);
            Pen ind(C_ORANGE_LIT, 4.f);
            ind.SetStartCap(LineCapRound);
            ind.SetEndCap(LineCapRound);
            g.DrawLine(&ind, c.cx + cosf(a) * ri * 0.25f, c.cy + sinf(a) * ri * 0.25f,
                       c.cx + cosf(a) * ri * 0.85f, c.cy + sinf(a) * ri * 0.85f);
            /* Level arc for the gold knobs and volume. */
            float level = -1;
            if (running && c.kind == K_GOLD) {
                int k = strcmp(c.id, "MOD_ENCODER_0") == 0 ? 0 : 1;
                float sum = 0;
                for (int j = 0; j < 4; j++) sum += v.gold[k][j] / 255.f;
                level = sum / 4.f;
            } else if (running && c.kind == K_MASTER) {
                level = v.master / 16.f;
            }
            if (level >= 0) {
                SolidBrush on(C_ORANGE_LIT);
                int lit = (int)roundf(level * 10);
                for (int t = 0; t <= 10 && t <= lit; t++) {
                    if (lit == 0) break;
                    float ta = (float)((135 + t * 27) * M_PI / 180.0);
                    float rx = c.cx + cosf(ta) * (r + 15), ry = c.cy + sinf(ta) * (r + 15);
                    g.FillEllipse(&on, rx - 3.2f, ry - 3.2f, 6.4f, 6.4f);
                }
            }
            if (prs) {
                SolidBrush d(Color(60, 0, 0, 0));
                g.FillEllipse(&d, c.cx - ri, c.cy - ri, ri * 2, ri * 2);
            } else if (hov) {
                Pen hp(Color(200, 228, 92, 30), 2.5f);
                g.DrawEllipse(&hp, c.cx - r - 4, c.cy - r - 4, (r + 4) * 2, (r + 4) * 2);
            }
        }
    }

    /* OLED. */
    {
        uint8_t px[48][128];
        if (running) {
            memcpy(px, v.oled, sizeof(px));
        } else {
            wstr st = get_status();
            LONG s = g_state;
            if (s == ES_OFF) {
                if (st.empty()) st = g_fwInfo.valid ? L"POWER OFF - PRESS POWER" : L"LOAD A FIRMWARE FILE";
                oled_text(px, L"deluge", st, true);
            } else {
                oled_text(px, L"deluge", st.empty() ? L"STARTING" : st, true);
            }
        }
        draw_oled(g, px);
    }

    /* Bottom bar: firmware readout and keys. */
    {
        Font *fSub = mkfont(g_fontUI, 19, FontStyleBold);
        Font *fDisp = mkfont(g_fontMono, 30, FontStyleRegular);
        Font *fKey = mkfont(g_fontUI, 21, FontStyleBold);
        wstr ver = g_fwInfo.version.empty() ? (g_fwInfo.valid ? L"(unknown)" : L"\x2014") : g_fwInfo.version;
        text(g, (L"FIRMWARE " + ver).c_str(), 786, 1630, 300, 30, fSub, C_TEXT, StringAlignmentNear);

        SolidBrush disp(Color(255, 16, 16, 17));
        fill_round(g, disp, 1368, 1594, 414, 82, 8);
        wstr name = g_set.firmware.empty() ? L"no firmware" : base_name(g_set.firmware);
        if (name.size() > 22) name = name.substr(0, 21) + L"\x2026";
        text(g, name.c_str(), 1368, 1594, 414, 82, fDisp, C_AMBER);

        for (int i = 0; i < NBAR; i++) {
            BarBtn &b = g_bar[i];
            bool hv = g_hover == 2000 + i;
            draw_key_body(g, b.x + b.w / 2, b.y + b.h / 2, b.w, b.h, false);
            Color tc(255, 236, 236, 236);
            if (i == 2) {
                LONG s = g_state;
                tc = s == ES_OFF ? Color(255, 236, 236, 236) : C_ORANGE_LIT;
                SolidBrush led(s == ES_RUN ? C_ORANGE_LIT : (s == ES_OFF ? Color(255, 78, 50, 36) : C_ORANGE));
                fill_round(g, led, b.x + 22, b.y + b.h - 16, b.w - 44, 5, 2);
            }
            if (hv) tc = C_ORANGE_LIT;
            text(g, b.label, b.x, b.y - (i == 2 ? 4 : 0), b.w, b.h, fKey, tc);
        }
        delete fSub; delete fDisp; delete fKey;
    }

    if (g_overlaySetup) draw_setup(g);
    if (g_overlayMsg) draw_message(g);
}

static void present(HDC dc)
{
    render();
    BitBlt(dc, 0, 0, g_W, g_H, g_backDC, 0, 0, SRCCOPY);
}

/* ------------------------------------------------------------------------ */
/* Input                                                                     */
/* ------------------------------------------------------------------------ */

static int hit_ctl(float lx, float ly)
{
    for (int i = 0; i < NCTL; i++) {
        Ctl &c = g_ctl[i];
        if (c.kind == K_BTN) {
            if (fabsf(lx - c.cx) <= BTN_W / 2.f + 3 && fabsf(ly - c.cy) <= BTN_H / 2.f + 3) return i;
        } else {
            float r = (float)ctl_radius(c) + 6;
            float dx = lx - c.cx, dy = ly - c.cy;
            if (dx * dx + dy * dy <= r * r) return i;
        }
    }
    return -1;
}

static int hit_pad(float lx, float ly)
{
    for (int c = 0; c < 18; c++)
        for (int r = 0; r < 8; r++) {
            int x, y;
            pad_center(c, r, &x, &y);
            if (fabsf(lx - x) <= PAD_SIZE / 2.f + 4 && fabsf(ly - y) <= PAD_SIZE / 2.f + 4) return c * 8 + r;
        }
    return -1;
}

static int hit_bar(float lx, float ly)
{
    for (int i = 0; i < NBAR; i++) {
        BarBtn &b = g_bar[i];
        if (lx >= b.x && lx <= b.x + b.w && ly >= b.y && ly <= b.y + b.h) return i;
    }
    return -1;
}

static int hit_setup(float lx, float ly)
{
    for (int i = 0; i < NROWS; i++) {
        float x, y, w, h;
        row_rect(i, &x, &y, &w, &h);
        if (lx >= x && lx <= x + w && ly >= y && ly <= y + h) return 3000 + i;
    }
    float bx = SET_X + SET_W - 185, by = SET_Y + SET_H - 74;
    if (lx >= bx && lx <= bx + 150 && ly >= by && ly <= by + 56) return 3999;
    return -1;
}

static int hit_msg(float lx, float ly)
{
    float w = 1300, h = 760, x = (CW - w) / 2, y = 380;
    float bx = x + w - 185, by = y + h - 84;
    if (lx >= bx && lx <= bx + 150 && ly >= by && ly <= by + 56) return 3998;
    return -1;
}

static bool emu_live() { return g_state == ES_RUN && g_vnc != INVALID_SOCKET; }

static void ctl_target(int i, int *x, int *y)
{
    *x = g_ctl[i].cx;
    *y = g_ctl[i].cy;
}

static void send_wheel_ctl(int i, int dir)
{
    Ctl &c = g_ctl[i];
    c.angle += dir * 18.f;
    if (!emu_live()) return;
    if (c.kind == K_MASTER) vnc_wheel(SK_MASTER_CX, SK_MASTER_CY, dir);
    else vnc_wheel(c.cx, c.cy, dir);
}

static void release_all_input();

static void show_message(const wstr &title, const wstr &textv)
{
    g_msgTitle = title;
    g_msgText = textv;
    g_overlayMsg = true;
    release_all_input();
    InvalidateRect(g_hwnd, NULL, FALSE);
}

static void choose_firmware()
{
    wchar_t file[MAX_PATH * 2] = L"";
    OPENFILENAMEW of = { sizeof(of) };
    of.hwndOwner = g_hwnd;
    of.lpstrFilter = L"Deluge firmware (*.bin;*.elf)\0*.bin;*.elf\0All files\0*.*\0";
    of.lpstrFile = file;
    of.nMaxFile = MAX_PATH * 2;
    wstr init = dir_exists(g_fwDir) ? g_fwDir : g_exeDir;
    of.lpstrInitialDir = init.c_str();
    of.lpstrTitle = L"Load Deluge firmware";
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&of)) {
        g_set.firmware = file;
        settings_save();
        g_fwInfo = fw_inspect(g_set.firmware);
        if (!g_fwInfo.valid)
            show_message(L"Firmware not usable", g_fwInfo.problem + L"\n\n" + g_set.firmware);
        else if (g_state != ES_OFF) {
            if (MessageBoxW(g_hwnd, L"Restart the emulator with this firmware now?", L"deluge",
                            MB_YESNO | MB_ICONQUESTION) == IDYES) {
                g_restartAfterStop = true;
                emu_stop();
            }
        }
    }
}

static void cycle_firmware(int dir)
{
    g_fwFiles = fw_list();
    if (g_fwFiles.empty()) { choose_firmware(); return; }
    int idx = -1;
    for (size_t i = 0; i < g_fwFiles.size(); i++)
        if (!_wcsicmp(g_fwFiles[i].c_str(), g_set.firmware.c_str())) idx = (int)i;
    int n = (int)g_fwFiles.size();
    idx = idx < 0 ? 0 : ((idx + dir) % n + n) % n;
    g_set.firmware = g_fwFiles[idx];
    settings_save();
    g_fwInfo = fw_inspect(g_set.firmware);
    if (g_state != ES_OFF) set_status(L"");
}

static void choose_sd_folder()
{
    IFileOpenDialog *dlg = NULL;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog, (void **)&dlg)))
        return;
    DWORD opts;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(L"Choose the folder to use as the Deluge SD card");
    IShellItem *cur = NULL;
    mkdirs(g_set.sdFolder);
    if (SUCCEEDED(SHCreateItemFromParsingName(g_set.sdFolder.c_str(), NULL, IID_IShellItem, (void **)&cur))) {
        dlg->SetFolder(cur);
        cur->Release();
    }
    if (SUCCEEDED(dlg->Show(g_hwnd))) {
        IShellItem *it = NULL;
        if (SUCCEEDED(dlg->GetResult(&it))) {
            wchar_t *p = NULL;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                g_set.sdFolder = strip_trailing_slash(p);
                settings_save();
                CoTaskMemFree(p);
                if (g_state != ES_OFF &&
                    MessageBoxW(g_hwnd, L"Restart the emulator with this SD folder now?", L"deluge",
                                MB_YESNO | MB_ICONQUESTION) == IDYES) {
                    g_restartAfterStop = true;
                    emu_stop();
                }
            }
            it->Release();
        }
    }
    dlg->Release();
}

static void setup_click(int row)
{
    switch (row) {
    case 0: g_set.lowLatency ^= 1; break;
    case 1: g_set.stableClock ^= 1; break;
    case 2: g_set.autoPower ^= 1; break;
    case 3: g_set.writeBack ^= 1; break;
    case 4: g_set.hints ^= 1; g_bgDirty = true; break;
    case 5: g_set.padNatural ^= 1; break;
    case 6: g_set.midi ^= 1; break;
    case 7: g_set.audio = g_set.audio == L"auto" ? L"sdl" : (g_set.audio == L"sdl" ? L"dsound" : L"auto"); break;
    case 8:
        if (g_state != ES_OFF) { show_message(L"Factory SD card", L"Power the emulator off first."); break; }
        if (g_downloading) break;
        if (MessageBoxW(g_hwnd, (L"Download the Synthstrom factory SD card contents into\n\n" + g_set.sdFolder +
                                 L"\n\nFiles with the same names will be replaced.").c_str(),
                        L"deluge", MB_OKCANCEL | MB_ICONQUESTION) == IDOK) {
            InterlockedExchange(&g_downloading, 1);
            HANDLE t = CreateThread(NULL, 0, download_thread, new wstr(g_set.sdFolder), 0, NULL);
            if (t) CloseHandle(t);
            g_overlaySetup = false;
        }
        break;
    case 9:
        mkdirs(g_set.sdFolder);
        ShellExecuteW(g_hwnd, L"open", g_set.sdFolder.c_str(), NULL, NULL, SW_SHOWNORMAL);
        break;
    case 10:
        ShellExecuteW(g_hwnd, L"open", path_join(g_logDir, L"emulator.log").c_str(), NULL, NULL, SW_SHOWNORMAL);
        break;
    }
    if (row <= 7) {
        settings_save();
        if (row <= 1 || row == 6 || row == 7) {
            if (g_state != ES_OFF) set_status(L"");
        }
    }
}

static void bar_click(int i)
{
    switch (i) {
    case 0: cycle_firmware(-1); break;
    case 1: cycle_firmware(+1); break;
    case 2:
        if (g_state == ES_OFF) {
            if (g_downloading) break;
            g_fwInfo = fw_inspect(g_set.firmware);
            if (!g_fwInfo.valid) { choose_firmware(); if (!g_fwInfo.valid) break; }
            emu_start();
        } else {
            emu_stop();
        }
        break;
    case 3: choose_sd_folder(); break;
    case 4: choose_firmware(); break;
    case 5: g_overlaySetup = !g_overlaySetup; release_all_input(); break;
    }
}

/* Keys currently held down (scancode with 0x80 for extended), for release on focus loss. */
static bool g_keyDown[256];

static uint32_t keysym_for(WPARAM vk)
{
    if (vk >= 'A' && vk <= 'Z') return (uint32_t)(vk - 'A' + 'a');
    if (vk >= '0' && vk <= '9') return (uint32_t)vk;
    switch (vk) {
    case VK_SPACE: return 0x20;
    case VK_RETURN: return 0xff0d;
    case VK_BACK: return 0xff08;
    case VK_TAB: return 0xff09;
    case VK_SHIFT: case VK_LSHIFT: return 0xffe1;
    case VK_RSHIFT: return 0xffe2;
    case VK_MENU: case VK_LMENU: return 0xffe9;
    case VK_RMENU: return 0xffea;
    case VK_LEFT: return 0xff51;
    case VK_UP: return 0xff52;
    case VK_RIGHT: return 0xff53;
    case VK_DOWN: return 0xff54;
    case VK_PRIOR: return 0xff55;
    case VK_NEXT: return 0xff56;
    case VK_HOME: return 0xff50;
    case VK_END: return 0xff57;
    case VK_OEM_COMMA: return ',';
    case VK_OEM_PERIOD: return '.';
    case VK_OEM_2: return '/';
    case VK_OEM_7: return '\'';
    case VK_OEM_5: return '\\';
    case VK_OEM_4: return '[';
    case VK_OEM_6: return ']';
    case VK_OEM_MINUS: return '-';
    case VK_OEM_PLUS: return '=';
    }
    if (vk >= VK_F1 && vk <= VK_F12) return (uint32_t)(0xffbe + (vk - VK_F1));
    return 0;
}

static void release_all_input()
{
    if (emu_live()) {
        for (int i = 0; i < 256; i++)
            if (g_keyDown[i]) vnc_key(false, 0, (uint32_t)i);
        if (g_ptrMask) { g_ptrMask = 0; vnc_pointer(g_ptrX, g_ptrY, 0); }
    }
    memset(g_keyDown, 0, sizeof(g_keyDown));
    g_ptrMask = 0;
    g_pressCtl = -1;
    g_pressPad = -1;
    g_rdrag = false;
    if (GetCapture() == g_hwnd) ReleaseCapture();
}

static void apply_window_mode()
{
    HMONITOR mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(mon, &mi);
    if (g_set.fullscreen) {
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        RECT r = mi.rcMonitor;
        SetWindowPos(g_hwnd, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        RECT r = mi.rcWork;
        int w = (r.right - r.left) * 85 / 100, h = (r.bottom - r.top) * 85 / 100;
        SetWindowPos(g_hwnd, HWND_TOP, r.left + (r.right - r.left - w) / 2, r.top + (r.bottom - r.top - h) / 2,
                     w, h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
}

static void on_resize(int w, int h)
{
    g_W = imax(w, 1);
    g_H = imax(h, 1);
    g_s = fminf((float)g_W / CW, (float)g_H / CH);
    g_ox = (g_W - CW * g_s) / 2;
    g_oy = (g_H - CH * g_s) / 2;
    g_bgDirty = true;
}

static void update_hover(int sx, int sy)
{
    float lx, ly;
    to_logical(sx, sy, &lx, &ly);
    int h = -1, ph = -1;
    if (g_overlayMsg) h = hit_msg(lx, ly);
    else if (g_overlaySetup) h = hit_setup(lx, ly);
    else {
        h = hit_ctl(lx, ly);
        if (h < 0) { int b = hit_bar(lx, ly); if (b >= 0) h = 2000 + b; }
        if (h < 0) ph = hit_pad(lx, ly);
    }
    if (h != g_hover || ph != g_padHover) {
        g_hover = h;
        g_padHover = ph;
        InvalidateRect(g_hwnd, NULL, FALSE);
    }
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        on_resize(LOWORD(lp), HIWORD(lp));
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        present(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER: {
        LONG seq = g_fbSeq;
        if (seq != g_fbSeqSeen) {
            g_fbSeqSeen = seq;
            view_sample();
            InvalidateRect(hwnd, NULL, FALSE);
        }
        /* Right-drag on a knob. */
        return 0;
    }
    case WM_APP_FRAME:
        return 0;
    case WM_APP_STATE:
        if (g_state == ES_OFF) {
            if (g_quitAfterStop) { DestroyWindow(hwnd); return 0; }
            if (g_restartAfterStop) { g_restartAfterStop = false; emu_start(); }
        }
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_APP_ERROR: {
        wstr *p = (wstr *)lp;
        size_t nl = p->find(L'\n');
        show_message(p->substr(0, nl), nl == wstr::npos ? L"" : p->substr(nl + 1));
        delete p;
        return 0;
    }
    case WM_APP_DLDONE:
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        int sx = GET_X_LPARAM(lp), sy = GET_Y_LPARAM(lp);
        if (g_rdrag && g_rdragCtl >= 0) {
            g_rdragAcc += (g_rdragY - sy) / g_s;
            g_rdragY = sy;
            while (g_rdragAcc >= 14) { send_wheel_ctl(g_rdragCtl, +1); g_rdragAcc -= 14; }
            while (g_rdragAcc <= -14) { send_wheel_ctl(g_rdragCtl, -1); g_rdragAcc += 14; }
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        update_hover(sx, sy);
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        g_hover = -1;
        g_padHover = -1;
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_LBUTTONDOWN: {
        SetFocus(hwnd);
        float lx, ly;
        to_logical(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), &lx, &ly);
        if (g_overlayMsg) {
            if (hit_msg(lx, ly) == 3998) { g_overlayMsg = false; InvalidateRect(hwnd, NULL, FALSE); }
            return 0;
        }
        if (g_overlaySetup) {
            int h = hit_setup(lx, ly);
            if (h == 3999) g_overlaySetup = false;
            else if (h >= 3000) setup_click(h - 3000);
            else if (lx < SET_X || lx > SET_X + SET_W || ly < SET_Y || ly > SET_Y + SET_H) g_overlaySetup = false;
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        int b = hit_bar(lx, ly);
        if (b >= 0) { bar_click(b); InvalidateRect(hwnd, NULL, FALSE); return 0; }
        int c = hit_ctl(lx, ly);
        if (c >= 0) {
            g_pressCtl = c;
            SetCapture(hwnd);
            if (emu_live()) {
                int x, y;
                ctl_target(c, &x, &y);
                if (g_ctl[c].kind == K_MASTER) { /* volume has no push */ }
                else { g_ptrMask |= 1; vnc_pointer(x, y, g_ptrMask); }
            }
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        int p = hit_pad(lx, ly);
        if (p >= 0) {
            g_pressPad = p;
            SetCapture(hwnd);
            if (emu_live()) {
                int x, y;
                pad_center(p / 8, p % 8, &x, &y);
                g_ptrMask |= 1;
                vnc_pointer(x, y, g_ptrMask);
            }
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (g_pressCtl >= 0 || g_pressPad >= 0) {
            int x = g_ptrX, y = g_ptrY;
            if (g_pressCtl >= 0) ctl_target(g_pressCtl, &x, &y);
            else pad_center(g_pressPad / 8, g_pressPad % 8, &x, &y);
            if (emu_live() && (g_ptrMask & 1)) { g_ptrMask &= ~1; vnc_pointer(x, y, g_ptrMask); }
            g_ptrMask &= ~1;
            g_pressCtl = -1;
            g_pressPad = -1;
            if (GetCapture() == hwnd && !g_rdrag) ReleaseCapture();
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    }
    case WM_RBUTTONDOWN: {
        float lx, ly;
        to_logical(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), &lx, &ly);
        if (g_overlaySetup || g_overlayMsg) return 0;
        int c = hit_ctl(lx, ly);
        if (c >= 0 && g_ctl[c].kind != K_BTN) {
            g_rdrag = true;
            g_rdragCtl = c;
            g_rdragAcc = 0;
            g_rdragY = GET_Y_LPARAM(lp);
            SetCapture(hwnd);
        }
        return 0;
    }
    case WM_RBUTTONUP:
        if (g_rdrag) {
            g_rdrag = false;
            g_rdragCtl = -1;
            if (GetCapture() == hwnd && g_pressCtl < 0 && g_pressPad < 0) ReleaseCapture();
        }
        return 0;
    case WM_MOUSEWHEEL: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        float lx, ly;
        to_logical(pt.x, pt.y, &lx, &ly);
        if (g_overlaySetup || g_overlayMsg) return 0;
        static int acc = 0;
        acc += GET_WHEEL_DELTA_WPARAM(wp);
        int c = hit_ctl(lx, ly);
        while (acc >= WHEEL_DELTA || acc <= -WHEEL_DELTA) {
            int dir = acc > 0 ? 1 : -1;
            acc -= dir * WHEEL_DELTA;
            if (c >= 0 && g_ctl[c].kind != K_BTN) send_wheel_ctl(c, dir);
        }
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }
    case WM_CAPTURECHANGED:
        if ((HWND)lp != hwnd && (g_pressCtl >= 0 || g_pressPad >= 0 || g_rdrag)) {
            if (emu_live() && (g_ptrMask & 1)) { g_ptrMask &= ~1; vnc_pointer(g_ptrX, g_ptrY, g_ptrMask); }
            g_ptrMask = 0;
            g_pressCtl = g_pressPad = -1;
            g_rdrag = false;
        }
        return 0;
    case WM_KILLFOCUS:
        release_all_input();
        return 0;
    case WM_SYSCOMMAND:
        if ((wp & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_SYSCHAR:
    case WM_CHAR:
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
        bool repeat = down && (lp & (1 << 30));
        if (down && wp == VK_F4 && (GetKeyState(VK_MENU) & 0x8000)) { PostMessageW(hwnd, WM_CLOSE, 0, 0); return 0; }
        if (down && wp == 'Q' && (GetKeyState(VK_CONTROL) & 0x8000)) { PostMessageW(hwnd, WM_CLOSE, 0, 0); return 0; }
        if (wp == VK_F11) {
            if (down && !repeat) { g_set.fullscreen ^= 1; settings_save(); apply_window_mode(); }
            return 0;
        }
        if (wp == VK_ESCAPE) {
            if (down && !repeat) {
                if (g_overlayMsg) g_overlayMsg = false;
                else g_overlaySetup = !g_overlaySetup;
                release_all_input();
                InvalidateRect(hwnd, NULL, FALSE);
            }
            return 0;
        }
        if (g_overlaySetup || g_overlayMsg) return 0;
        if (wp == VK_CONTROL || wp == VK_LWIN || wp == VK_RWIN) return 0;
        if (repeat) return 0;
        uint32_t sc = (lp >> 16) & 0xff;
        bool ext = (lp >> 24) & 1;
        if (wp == VK_CONTROL && ext) return 0; /* right Ctrl would freeze the panel */
        uint32_t code = sc | (ext ? 0x80 : 0);
        if (code == 0x9d) return 0;
        uint32_t ks = keysym_for(wp);
        if (code < 256) g_keyDown[code] = down;
        if (emu_live()) vnc_key(down, ks, code);
        /* Visual feedback for encoder keys. */
        if (down) {
            struct { WPARAM vk; const char *id; int dir; } ek[] = {
                { VK_LEFT, "X_ENC", -1 }, { VK_RIGHT, "X_ENC", 1 }, { VK_UP, "Y_ENC", -1 }, { VK_DOWN, "Y_ENC", 1 },
                { VK_OEM_6, "SELECT_ENC", -1 }, { VK_OEM_4, "SELECT_ENC", 1 }, { VK_OEM_MINUS, "TEMPO_ENC", -1 },
                { VK_OEM_PLUS, "TEMPO_ENC", 1 }, { VK_NEXT, "MOD_ENCODER_0", -1 }, { VK_PRIOR, "MOD_ENCODER_0", 1 },
                { VK_HOME, "MOD_ENCODER_1", -1 }, { VK_END, "MOD_ENCODER_1", 1 } };
            for (auto &e : ek)
                if (e.vk == wp)
                    for (int i = 0; i < NCTL; i++)
                        if (!strcmp(g_ctl[i].id, e.id)) g_ctl[i].angle += e.dir * 18.f;
        }
        return 0;
    }
    case WM_DROPFILES: {
        HDROP drop = (HDROP)wp;
        wchar_t file[MAX_PATH * 2];
        if (DragQueryFileW(drop, 0, file, MAX_PATH * 2)) {
            wstr f = file;
            if (dir_exists(f)) {
                g_set.sdFolder = strip_trailing_slash(f);
                settings_save();
                show_message(L"SD card folder set", f + L"\n\nIt is used the next time you power on.");
            } else if (ends_with_ci(f, L".bin") || ends_with_ci(f, L".elf")) {
                g_set.firmware = f;
                settings_save();
                g_fwInfo = fw_inspect(f);
                if (!g_fwInfo.valid) show_message(L"Firmware not usable", g_fwInfo.problem);
                else if (g_state == ES_OFF) emu_start();
                else { g_restartAfterStop = true; emu_stop(); }
            }
        }
        DragFinish(drop);
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }
    case WM_CLOSE:
        if (g_state != ES_OFF) {
            g_quitAfterStop = true;
            emu_stop();
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ------------------------------------------------------------------------ */
/* Self-test render (used by the build to produce a preview image)           */
/* ------------------------------------------------------------------------ */

static int encoder_clsid(const WCHAR *mime, CLSID *clsid)
{
    UINT num = 0, size = 0;
    GetImageEncodersSize(&num, &size);
    if (!size) return -1;
    std::vector<uint8_t> buf(size);
    ImageCodecInfo *info = (ImageCodecInfo *)buf.data();
    GetImageEncoders(num, size, info);
    for (UINT i = 0; i < num; i++)
        if (!wcscmp(info[i].MimeType, mime)) { *clsid = info[i].Clsid; return (int)i; }
    return -1;
}

static void selftest_render(const wstr &out, int w, int h)
{
    on_resize(w, h);
    g_state = ES_RUN;
    g_view.have = true;
    for (int c = 0; c < 18; c++)
        for (int r = 0; r < 8; r++) {
            uint32_t col = 0;
            if (c < 16 && (r == 2 || r == 5) && (c % 4 == 0)) col = 0xff2010;
            else if (c < 16 && r == 3 && c % 3 == 1) col = 0x2060ff;
            else if (c < 16 && r == 6 && (c == 2 || c == 9)) col = 0xe0d020;
            else if (c == 16) col = 0x30ff40;
            else if (c == 17 && r < 3) col = 0xff60c0;
            g_view.pad[c][r] = col;
        }
    oled_text(g_view.oled, L"SONG", L"120 BPM  KIT: 000 TR-808", true);
    for (int i = 0; i < NCTL; i++) {
        if (!strcmp(g_ctl[i].id, "PLAY") || !strcmp(g_ctl[i].id, "SESSION_VIEW") || !strcmp(g_ctl[i].id, "KIT") ||
            !strcmp(g_ctl[i].id, "MOD1"))
            g_view.led[i] = 1;
        if (g_ctl[i].kind != K_BTN) g_ctl[i].angle = (float)(i * 47 % 300 - 150);
    }
    for (int j = 0; j < 4; j++) { g_view.gold[0][j] = j < 3 ? 255 : 0; g_view.gold[1][j] = j < 1 ? 255 : 0; }
    g_view.master = 12;
    g_fwInfo = fw_inspect(g_set.firmware);
    g_hwnd = NULL;
    build_background();
    if (getenv("DELUGE_SELFTEST_SETUP")) g_overlaySetup = true;
    render();
    Bitmap bmp(g_backBmp, NULL);
    CLSID png;
    if (encoder_clsid(L"image/png", &png) >= 0) bmp.Save(out.c_str(), &png, NULL);
}

/* ------------------------------------------------------------------------ */
/* Entry point                                                               */
/* ------------------------------------------------------------------------ */

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    GdiplusStartupInput gsi;
    ULONG_PTR gtok;
    GdiplusStartup(&gtok, &gsi, NULL);
    InitializeCriticalSection(&g_fbLock);
    InitializeCriticalSection(&g_sendLock);
    InitializeCriticalSection(&g_statusLock);

    init_paths();
    settings_load();

    /* Command line: [firmware] [--sd folder] [--windowed] [--selftest out.png WxH] */
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++) {
        wstr a = argv[i];
        if (a == L"--sd" && i + 1 < argc) g_set.sdFolder = strip_trailing_slash(argv[++i]);
        else if (a == L"--windowed") g_set.fullscreen = 0;
        else if (a == L"--selftest" && i + 1 < argc) {
            wstr out = argv[++i];
            int w = 1920, h = 1080;
            if (i + 1 < argc) swscanf(argv[++i], L"%dx%d", &w, &h);
            if (g_set.firmware.empty()) { auto l = fw_list(); if (!l.empty()) g_set.firmware = l[0]; }
            selftest_render(out, w, h);
            GdiplusShutdown(gtok);
            return 0;
        } else if (!a.empty() && a[0] != L'-') g_set.firmware = a;
    }
    if (argv) LocalFree(argv);

    /* Default firmware: first OLED image in the firmware folder. */
    if (g_set.firmware.empty() || !file_exists(g_set.firmware)) {
        auto l = fw_list();
        wstr pick;
        for (auto &f : l) if (upper(base_name(f)).find(L"7SEG") == wstr::npos) { pick = f; break; }
        if (pick.empty() && !l.empty()) pick = l[0];
        g_set.firmware = pick;
    }
    g_fwInfo = fw_inspect(g_set.firmware);
    settings_save();

    /* Kill the emulator with us if we crash. */
    g_job = CreateJobObjectW(NULL, NULL);
    if (g_job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = L"deluge_byte";
    RegisterClassExW(&wc);
    g_hwnd = CreateWindowExW(WS_EX_ACCEPTFILES, wc.lpszClassName, L"deluge \x2014 byte", WS_POPUP,
                             0, 0, 1280, 800, NULL, NULL, inst, NULL);
    apply_window_mode();
    SetTimer(g_hwnd, 1, 15, NULL);

    if (g_set.autoPower && g_fwInfo.valid) emu_start();

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (g_proc) TerminateProcess(g_proc, 0);
    GdiplusShutdown(gtok);
    WSACleanup();
    CoUninitialize();
    return 0;
}
