// RiftApartVR. Copyright (c) 2026 scubasteve2365. MIT licence.
//
// A WINHTTP.dll proxy (the game imports it directly, so this loads before the game's own code runs).
// Build 2: logging hooks that change nothing, plus live test commands that do. No command runs by itself.
#include <windows.h>
#include <MinHook.h>
#include "capture.h"
#include "xr.h"
#include "mvfix.h"
#include <d3d12.h>
#include <wincodec.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <dxgi1_4.h>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#undef small
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#include <map>
#include <set>
#include <array>
#include <mutex>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#define BUILD_NUMBER 137
#define MOD_VERSION "1.3.4"
#define MOD_WIDEN2(x) L##x
#define MOD_WIDEN(x) MOD_WIDEN2(x)
#define MOD_VERSION_W MOD_WIDEN(MOD_VERSION)  // one version number: the menu label had stayed at 1.2.4 through 1.3

// The stubs in winhttp_stubs.asm jump through this table.
static const char* const kNames[] = {
#include "winhttp_names.inc"
};
extern "C" void* g_realWinhttp[sizeof(kNames) / sizeof(kNames[0])] = {};

static FILE* g_log = nullptr;
static ULONGLONG g_start = 0;
static std::wstring g_dir;
static uint8_t* g_base = nullptr;
static size_t g_textStart = 0, g_textSize = 0;
static void** g_activeViewPtr = nullptr;

void Log(const char* fmt, ...) {
    if (!g_log) return;
    char line[1024];
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof(line), fmt, a);
    va_end(a);
    fprintf(g_log, "%8.3f %s\n", (GetTickCount64() - g_start) / 1000.0, line);
    fflush(g_log);
}

// ---- A launch overwrites the mod's log and the game's. Keep the last ones, and list them with the game's crash dumps. ----
// Runs before the mod's log opens. Windows file calls only, since the loader may still be busy.
static void KeepLogHistory() {
    const std::wstring dir = g_dir + L"vrlab_logs\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring modLog = g_dir + L"RiftApartVR.log";
    wchar_t profile[MAX_PATH] = {};
    GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    const std::wstring docs = std::wstring(profile) + L"\\Documents\\Ratchet & Clank - Rift Apart\\";
    const std::wstring gameLog = docs + L"Ratchet & Clank - Rift Apart.log";
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (GetFileAttributesExW(modLog.c_str(), GetFileExInfoStandard, &a)) {
        SYSTEMTIME t{};
        FileTimeToSystemTime(&a.ftLastWriteTime, &t);
        wchar_t stamp[32];
        swprintf_s(stamp, L"%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        MoveFileExW(modLog.c_str(), (dir + L"mod-" + stamp + L".log").c_str(), MOVEFILE_REPLACE_EXISTING);
        CopyFileW(gameLog.c_str(), (dir + L"game-" + stamp + L".log").c_str(), FALSE);
    }
    // Names sort by time. Keep the newest 40 logs, 20 launches.
    std::vector<std::wstring> logs;
    WIN32_FIND_DATAW f{};
    HANDLE h = FindFirstFileW((dir + L"*.log").c_str(), &f);
    if (h != INVALID_HANDLE_VALUE) {
        do logs.push_back(f.cFileName);
        while (FindNextFileW(h, &f));
        FindClose(h);
    }
    std::sort(logs.begin(), logs.end(), [](const std::wstring& x, const std::wstring& y) { return x.substr(x.find(L'-')) > y.substr(y.find(L'-')); });
    for (size_t i = 40; i < logs.size(); ++i) DeleteFileW((dir + logs[i]).c_str());
    if (logs.size() > 40) logs.resize(40);
    FILE* index = nullptr;
    if (_wfopen_s(&index, (dir + L"index.txt").c_str(), L"w") != 0 || !index) return;
    for (const std::wstring& l : logs) fwprintf(index, L"log %ls\n", l.c_str());
    h = FindFirstFileW((docs + L"*.mdmp").c_str(), &f);
    if (h != INVALID_HANDLE_VALUE) {
        do fwprintf(index, L"dump %ls\n", f.cFileName);
        while (FindNextFileW(h, &f));
        FindClose(h);
    }
    fclose(index);
}

// Lab: the order things happen in, one letter each, for finding why a frame loses its image.
// T tick, M third view submitted, s third view skipped, A B eyes' tone map, m its tone map, P present, then in the XR code:
// o an image sent, n no new image yet, c no frame open.
static std::atomic<int> g_seqLeft{0};
static char g_seq[4096];
static std::atomic<int> g_seqAt{0};
static std::atomic<uint32_t> g_seqCount[128];
void SeqNote(char c) {
    g_seqCount[c & 127].fetch_add(1, std::memory_order_relaxed);
    if (g_seqLeft.load(std::memory_order_relaxed) <= 0) return;
    const int i = g_seqAt.fetch_add(1);
    if (i < static_cast<int>(sizeof(g_seq)) - 1) g_seq[i] = c;
    if (i == 400) {
        g_seqLeft = 0;
        g_seq[(std::min)(i + 1, static_cast<int>(sizeof(g_seq)) - 1)] = 0;
        Log("SEQ %s", g_seq);
        g_seqAt = 0;
    }
}

// Reads a block of game memory, surviving an address that has gone away.
static bool SafeCopy(void* out, const void* from, size_t n) {
    __try {
        memcpy(out, from, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void FindSections() {
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_base);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(g_base + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    Log("EXE base %p image size %x link time %x", g_base, nt->OptionalHeader.SizeOfImage, nt->FileHeader.TimeDateStamp);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (!memcmp(sec[i].Name, ".text", 5)) {
            g_textStart = sec[i].VirtualAddress;
            g_textSize = sec[i].Misc.VirtualSize;
        }
    }
}

// Two one-line functions compare a pointer to the active view globals: cmp rcx,[rip+x]; sete al; ret
static void FindActiveView() {
    const uint8_t* t = g_base + g_textStart;
    std::vector<size_t> hits;
    for (size_t i = 0; i + 11 < g_textSize; ++i) {
        if (t[i] == 0x48 && t[i + 1] == 0x3B && t[i + 2] == 0x0D && t[i + 7] == 0x0F && t[i + 8] == 0x94 && t[i + 9] == 0xC0 && t[i + 10] == 0xC3)
            hits.push_back(i);
    }
    Log("SIG active view tests: %zu hits", hits.size());
    for (size_t h : hits) Log("SIG   hit rva %zx", g_textStart + h);
    if (hits.size() == 2 && hits[1] - hits[0] == 16) {
        int32_t d = *reinterpret_cast<const int32_t*>(t + hits[1] + 3);
        g_activeViewPtr = reinterpret_cast<void**>(const_cast<uint8_t*>(t) + hits[1] + 7 + d);
        Log("SIG active view global rva %zx", reinterpret_cast<uint8_t*>(g_activeViewPtr) - g_base);
    } else {
        Log("SIG active view NOT FOUND, this build of the game is not known");
    }
}

static void LogView() {
    if (!g_activeViewPtr) return;
    void* view = nullptr;
    if (!SafeCopy(&view, g_activeViewPtr, sizeof(view)) || !view) {
        Log("VIEW none");
        return;
    }
    float cam[16], proj[16];
    if (!SafeCopy(cam, view, sizeof(cam)) || !SafeCopy(proj, static_cast<uint8_t*>(view) + 0x1c0, sizeof(proj))) {
        Log("VIEW unreadable %p", view);
        return;
    }
    const double vfov = proj[5] != 0 ? 2.0 * atan(1.0 / fabs(proj[5])) * 57.29577951 : 0;
    const double aspect = proj[0] != 0 ? fabs(proj[5] / proj[0]) : 0;
    Log("VIEW %p pos %.3f %.3f %.3f forward %.3f %.3f %.3f vfov %.2f aspect %.3f near %.3f", view, cam[12], cam[13], cam[14], cam[8], cam[9], cam[10], vfov, aspect, proj[14]);
}

// ---- engine addresses, RVAs for build v3.630.1.0, each checked against its first bytes before use ----
struct Target {
    const char* name;
    size_t rva;
    const char* bytes;
};
static const Target kOffscreenRenderAll{"OffscreenRenderAll", 0x12bb1c0, "\x48\x89\x5c\x24\x08\x57\x48\x83\xec\x20\x33\xdb"};
static const Target kCameraSubmit{"CameraSubmit", 0x12324e0, "\x48\x3b\xd1\x74\x7c\x48\x8b\xc1\x41\xb8\x08"};
static const Target kOffscreenCreate{"OffscreenCreate", 0x1239af0, "\x48\x89\x5c\x24\x10\x48\x89\x6c\x24\x18\x57\x48\x83\xec\x60"};
static const Target kSceneSubmit{"SceneSubmit", 0x12bb640, "\x44\x88\x4c\x24\x20\x48\x89\x54\x24\x10\x55\x53\x56\x57"};
static const Target kViewCreate{"ViewCreate", 0x1238fb0, "\x48\x89\x5c\x24\x08\x48\x89\x6c\x24\x10\x48\x89\x74\x24\x18\x48\x89\x7c\x24\x20\x41\x56"};
static const Target kLensPersp{"LensPersp", 0x1213240, "\x48\x8b\xc4\x48\x89\x58\x08\x55\x48\x8d\x6c\x24\x80"};
static const Target kLensPose{"LensPose", 0x1214150, "\x40\x53\x48\x83\xec\x60\x0f\x10\x02\x48\x8b\xd9\x0f\x11"};
static const Target kJitter{"Jitter", 0x1234030, "\x48\x89\x5c\x24\x08\x48\x89\x74\x24\x10\x48\x89\x7c\x24\x18\x41\x56"};
static const Target kBufferSize{"BufferSize", 0x120c2e0, "\x48\x89\x5c\x24\x08\x48\x89\x74\x24\x10\x48\x89\x7c\x24\x18\x55\x41\x54"};
static const Target kTone{"Tone", 0x11dc080, "\x48\x8b\xc4\x48\x89\x50\x10\x55\x53\x56\x57\x41"};
static const Target kUpscalePass{"UpscalePass", 0x11df5a0, "\x85\xd2\x0f\x8e\xbf\x0c"};
static const Target kSlConstants{"SlConstants", 0x1238930, "\x48\x89\x5c\x24\x08\x48\x89\x74\x24\x10"};
static const Target kUpEval{"UpscalerEvaluate", 0x16e87b0, "\x40\x55\x53\x56\x57\x41\x54\x41\x55"};
static const Target kUpEvalDlss{"DlssEvaluate", 0x16e8100, "\x48\x89\x5c\x24\x08\x48\x89\x74\x24\x10"};
static const Target kFinalizeQueries{"FinalizeQueries", 0x1227c50, "\x40\x53\x56\x48\x83\xec\x48"};
static const Target kOcclUpdate{"OcclUpdate", 0x1188fa0, "\x48\x8b\xc4\x48\x89\x58\x08\x48\x89\x70\x10\x48"};
static const Target kCameraPush{"CameraPush", 0xfc7110, "\x40\x53\x57\x41\x56\x48\x81\xec\x30\x05"};
static const size_t kManager = 0x6739a10;
    // ViewContextManager
static const size_t kShowSlot = 0x5339598;   // the game draws this offscreen slot over the active view

static bool Check(const Target& t) {
    const bool ok = memcmp(g_base + t.rva, t.bytes, strlen(t.bytes)) == 0;
    Log("TARGET %s rva %zx %s", t.name, t.rva, ok ? "ok" : "BYTES DIFFER, refusing");
    return ok;
}

struct OffscreenDesc {
    const char* name;
    float nearZ, farZ, fovDegrees;
    uint32_t width, height, format;
    void* sizeSource;
    uint8_t useSource;
    uint32_t kind;
    int32_t unknown;
};
static_assert(offsetof(OffscreenDesc, width) == 0x14 && offsetof(OffscreenDesc, sizeSource) == 0x20 && offsetof(OffscreenDesc, useSource) == 0x28 && offsetof(OffscreenDesc, kind) == 0x2c && offsetof(OffscreenDesc, unknown) == 0x30, "layout");

using SceneSubmitFn = void*(__fastcall*)(uint8_t*, void*, uint32_t, char);
using RenderAllFn = void(__fastcall*)();
using CameraSubmitFn = void(__fastcall*)(uint8_t*, const uint8_t*);
using OffscreenCreateFn = uint8_t*(__fastcall*)(uint8_t*, OffscreenDesc*);
static const char kEyeName[] = "RiftApartVR eye test";
static std::atomic<ULONGLONG> g_rebuildTick{0};
static std::atomic<uint32_t> g_createViewKind{0};  // 3 makes the engine treat the view as a child of the main view
using ViewCreateFn = void(__fastcall*)(uint8_t*, const char*, void*, void*, void*, uint64_t, void*, uint32_t);
static ViewCreateFn g_origViewCreate;
static uint8_t* ActiveView();
static void __fastcall HookViewCreate(uint8_t* view, const char* name, void* buffers, void* a4, void* a5, uint64_t kind, void* parent, uint32_t a8) {
    if (name == kEyeName) g_rebuildTick = GetTickCount64();
    if (name == kEyeName && g_createViewKind != 0) {
        kind = g_createViewKind == 9 ? 0 : g_createViewKind.load();
        if (kind == 3) parent = ActiveView();
        Log("EYE view %p ctor kind %llu parent %p", view, kind, parent);
    }
    g_origViewCreate(view, name, buffers, a4, a5, kind, parent, a8);
}

// Eyes get their own full buffer set at their own size, whatever the game's window or resolution setting is.
using BufferSizeFn = void(__fastcall*)(uint8_t*, const char*, uint32_t, uint32_t, int, char);
static BufferSizeFn g_origBufferSize;
// Percent of the eye's size that the scene is drawn at, DLSS making up the rest. 100 is DLAA.
// -1: the size the game's own DLSS choice gives its own view.
static std::atomic<int> g_eyeRenderPercent{-1};
static std::atomic<uint32_t> g_eyeRenderW{0}, g_eyeRenderH{0};
static std::atomic<uint32_t> g_forceW{0}, g_forceH{0};
static void __fastcall HookBufferSize(uint8_t* buffers, const char* name, uint32_t w, uint32_t h, int kind, char align) {
    const bool ours = name == kEyeName && g_forceW != 0;
    uint32_t outW = w, outH = h;
    if (ours) {
        // The size passed in, kept at +0x14908, is what the scene is drawn at. +0x14910 on is the size after upscaling.
        outW = g_forceW;
        outH = g_forceH;
        // Only DLSS can make up the difference. With any other choice in the game's menu the eyes draw at full size.
        const int aaType = *reinterpret_cast<int*>(g_base + 0x533959c);
        int percent = g_eyeRenderPercent.load();
        if (percent < 0) {
            // The game's quality setting, live: settings object +0xc0, 0 Ultra Performance, 1 Performance, 2 Balanced, 3 Quality
            // (read from the game's log per registry value). Other values log as Quality too.
            static const int kRatios[] = {33, 50, 58, 67};
            percent = 67;
            uint8_t* app = *reinterpret_cast<uint8_t**>(g_base + 0x684bda0);
            uint8_t* obj = app ? *reinterpret_cast<uint8_t**>(app) : nullptr;
            if (obj) {
                using GetSettingsFn = uint8_t*(__fastcall*)(uint8_t*);
                uint8_t* settings = (*reinterpret_cast<GetSettingsFn**>(obj))[0x130 / 8](obj);
                const int q = settings ? *reinterpret_cast<int*>(settings + 0xc0) : 3;
                if (q >= 0 && q < 4) percent = kRatios[q];
                Log("EYE game DLSS quality %d", q);
            }
        }
        if (aaType != 0) percent = 100;
        Log("EYE scene percent %d (setting %d, game aa type %d)", percent, g_eyeRenderPercent.load(), aaType);
        w = (outW * percent / 100 + 7) & ~7u;
        h = (outH * percent / 100 + 7) & ~7u;
        g_eyeRenderW = w;
        g_eyeRenderH = h;
        *reinterpret_cast<void**>(buffers + 0x14990) = nullptr;  // no sharing with, or clamping to, the main view's set
    }
    g_origBufferSize(buffers, name, w, h, kind, align);
    if (ours) {
        for (size_t off : {size_t{0x14910}, size_t{0x14918}, size_t{0x14920}}) {
            reinterpret_cast<uint32_t*>(buffers + off)[0] = outW;
            reinterpret_cast<uint32_t*>(buffers + off)[1] = outH;
        }
        Log("EYE buffers %p output %ux%u scene %ux%u kind %d", buffers, outW, outH, w, h, kind);
    }
}

// The tone mapper gives views with a negative id (+0xf90, all offscreen views) a plainer treatment. Eyes want the main view's.
using ToneFn = void*(__fastcall*)(void*, void*, void*, uint8_t*, void*, uint64_t);
static ToneFn g_origTone;
static std::atomic<bool> g_toneFix{true};
// The tone map blends the game's whole UI into the view from the overlay target (0x67334c0 + 0x230, its resource word at
// +0x98) when the view is not "generic". Eyes need that path for colour, not the UI: the UI goes on its own quads.
// 0x678e710 is the game's own neutral stand-in, used when it runs without the overlay (0x11dc080).
static std::atomic<bool> g_eyeNoUi{true};
// The overlay is cleared every frame and drawn only in the game's own view's work. Set when that view reaches the tone map.
static std::atomic<bool> g_overlayFresh{false};
static std::atomic<int> g_wantHudShot{0};
static std::string g_rbShotName;
static const size_t kOverlayResource = 0x67334c0 + 0x230 + 0x98, kNeutralResource = 0x678e710;
static std::atomic<uint8_t*> g_eyeA{nullptr}, g_eyeB{nullptr};
static std::atomic<float> g_eyeLod{0.f};  // lab: forced eye level of detail value, 0 the game's
static std::atomic<uint32_t> g_eyeLodOff{0x1d14};
// Alternate eye, a menu option on top of native stereo: one eye drawn per tick. Off on the vendor screen and flat screens.
static std::atomic<bool> g_alternateSetting{false}, g_alternateNow{false}, g_rebuildSetting{false};
static std::atomic<int> g_reticleMode{7};  // 7 the game's reticle hidden (HideGameReticle in the ini), 0 left alone (lab: reticle 0)
static std::atomic<bool> g_reticleHooked{false};
static void* __fastcall HookTone(void* a, void* b, void* c, uint8_t* view, void* e, uint64_t generic) {
    if (g_toneFix && view) {
        uint8_t* owner = *reinterpret_cast<uint8_t**>(view + 0x1ff8);
        if (owner && (owner == g_eyeA.load() || owner == g_eyeB.load())) {
            generic = 0;
            if (g_eyeNoUi) {
                SeqNote(owner == g_eyeA.load() ? 'A' : 'B');
                if (owner == g_eyeA.load()) XrMarkRendered(0, reinterpret_cast<const float*>(view + 0x30));
                else if (g_alternateNow.load()) XrMarkRendered(1, reinterpret_cast<const float*>(view + 0x30));
                uint64_t* overlay = reinterpret_cast<uint64_t*>(g_base + kOverlayResource);
                const uint64_t saved = *overlay;
                *overlay = *reinterpret_cast<uint64_t*>(g_base + kNeutralResource);
                void* r = g_origTone(a, b, c, view, e, generic);
                *overlay = saved;
                return r;
            }
        }
    }
    if (view) {
        // The render thread's copy of the view holds the camera this image was drawn with.
        uint8_t* owner = *reinterpret_cast<uint8_t**>(view + 0x1ff8);
        if (owner && owner == g_eyeA.load()) XrMarkRendered(0, reinterpret_cast<const float*>(view + 0x30));
        else if (owner && owner == g_eyeB.load() && g_alternateNow.load()) XrMarkRendered(1, reinterpret_cast<const float*>(view + 0x30));
        // Offscreen views, eyes among them, have a negative id. The game's own view does not.
        if (*reinterpret_cast<int*>(view + 0xf90) >= 0) {
            g_overlayFresh = true;
            SeqNote('m');
        } else {
            SeqNote('x');
        }
    }
    return g_origTone(a, b, c, view, e, generic);
}

// ---- what kind of camera is the game using? MSVC RTTI names the class. ----
static std::string RttiName(void* obj) {
    uint8_t* vt = nullptr;
    if (!SafeCopy(&vt, obj, 8) || !vt) return "?";
    uint8_t* col = nullptr;
    if (!SafeCopy(&col, vt - 8, 8) || !col) return "?";
    int32_t td = 0;
    if (!SafeCopy(&td, col + 0xc, 4)) return "?";
    char name[96] = {};
    if (!SafeCopy(name, g_base + td + 0x10, sizeof(name) - 1)) return "?";
    return name;
}
using CameraPushFn = void(__fastcall*)(int64_t*, int);
static CameraPushFn g_origCameraPush;
static std::mutex g_camLock;
static void* g_lastCamVt[8];
static std::string g_camClass;
static uint8_t* MainCameraObject(int64_t* sys, int slot) {
    int64_t cam = 0;
    int64_t list = 0;
    if (SafeCopy(&list, sys + 0xf, 8) && list) SafeCopy(&cam, reinterpret_cast<int64_t*>(list) + slot, 8);
    if (!cam) {
        SafeCopy(&list, sys, 8);
        if (list) SafeCopy(&cam, reinterpret_cast<int64_t*>(list) + slot, 8);
    }
    return reinterpret_cast<uint8_t*>(cam);
}
static std::atomic<bool> g_wantCamTree{false};
// Lists fields of a camera object that point at objects with RTTI, following those in the Camera2 family.
static void WalkCam(uint8_t* obj, int depth) {
    if (depth > 3) return;
    for (size_t off = 8; off < 0x400; off += 8) {
        uint8_t* p = nullptr;
        if (!SafeCopy(&p, obj + off, 8) || reinterpret_cast<uint64_t>(p) < 0x10000 || p == obj) continue;
        uint8_t* vt = nullptr;
        if (!SafeCopy(&vt, p, 8)) continue;
        if (vt < g_base + 0x2e37000 || vt >= g_base + 0x512c000) continue;  // vtables live in .rdata
        const std::string n = RttiName(p);
        if (n.size() < 4 || n[0] != '.' || n[1] != '?') continue;
        if (n.find("Camera") == std::string::npos && n.find("Cine") == std::string::npos && n.find("Hero") == std::string::npos) continue;
        Log("CAMTREE %*s+%zx %p %s", depth * 2, "", off, p, n.c_str());
        if (n.find("Camera2") != std::string::npos) WalkCam(p, depth + 1);
    }
}
static void __fastcall HookCameraPush(int64_t* sys, int slot) {
    if (slot >= 0 && slot < 8) {
        if (uint8_t* cam = MainCameraObject(sys, slot)) {
            void* vt = nullptr;
            if (SafeCopy(&vt, cam, 8) && vt != g_lastCamVt[slot]) {
                g_lastCamVt[slot] = vt;
                const std::string n = RttiName(cam);
                Log("CAMCLASS slot %d %s", slot, n.c_str());
                if (slot == 0) {
                    std::lock_guard<std::mutex> l(g_camLock);
                    g_camClass = n;
                }
            }
        }
    }
    if (slot == 0 && g_wantCamTree.exchange(false)) {
        Log("CAMTREE system %p %s", sys, RttiName(sys).c_str());
        // Report every RTTI object reachable from the camera system: fields, and pointer arrays in its fields.
        for (size_t off = 0; off < 0x300; off += 8) {
            uint8_t* p = nullptr;
            if (!SafeCopy(&p, reinterpret_cast<uint8_t*>(sys) + off, 8) || reinterpret_cast<uint64_t>(p) < 0x10000) continue;
            const std::string n = RttiName(p);
            if (n.size() > 4 && n[0] == '.') Log("CAMTREE +%zx %p %s", off, p, n.c_str());
            for (size_t j = 0; j < 12; ++j) {
                uint8_t* q = nullptr;
                if (!SafeCopy(&q, p + j * 8, 8) || reinterpret_cast<uint64_t>(q) < 0x10000) continue;
                const std::string m = RttiName(q);
                if (m.size() > 4 && m[0] == '.') {
                    Log("CAMTREE +%zx[%zu] %p %s", off, j, q, m.c_str());
                    if (m.find("Camera2") != std::string::npos) WalkCam(q, 1);
                }
            }
        }
    }
    g_origCameraPush(sys, slot);
}

static SceneSubmitFn g_origSceneSubmit;
static RenderAllFn g_origRenderAll;
static CameraSubmitFn g_origCameraSubmit;

static std::atomic<uint64_t> g_frames{0};
static std::mutex g_statsLock;
static std::map<std::pair<size_t, void*>, uint64_t> g_cameraSubmits;
static std::map<void*, uint64_t> g_sceneSubmits;
static std::map<void*, uint32_t> g_sceneMask;

// Test commands set these, and the game's own thread acts on them at the top of the offscreen pass.
static bool g_haveCentre = false;
static std::atomic<bool> g_xrEyes{false};
static std::atomic<int> g_wantCreate{0};
static std::atomic<uint32_t> g_createW{1920}, g_createH{1080}, g_createKind{2};
static void CreateEyeImpl();
static std::vector<uint8_t*> g_eyes;
static std::mutex g_eyesLock;
static std::atomic<bool> g_copyCamera{false};
static std::atomic<bool> g_stereo{false};
static std::atomic<float> g_ipd{0.064f};
static std::atomic<bool> g_wantRecenter{false}, g_pace{true}, g_shareLum{false};
static std::atomic<float> g_worldScale{1.0f};
// 0 off: the camera tilts the world. 1 on: level always. 2 auto: level, except while the camera itself leans over, as on gravity walls.
static std::atomic<int> g_levelCamera{2};
static float g_levelBlend = 0;
// The engine's lens takes the top of the picture first, measured along its downward Y: minus OpenXR's up, then minus its down.
static std::atomic<bool> g_lensFix{true};
// Eye jitter: 0 none, 1 the game's value resized from the flat view's pixels to the eye's, 2 the flat view's value as it is.
static std::atomic<int> g_eyeJitter{1};
static float g_lastFacing[2] = {0, 1};
static float g_centre[3], g_centreYaw;
// Off-centre perspective from edges, then the pose: the same two steps the game's own camera builders end with.
// Edges are tangents: left, right, bottom, top, as OpenXR gives them.
using LensPerspFn = void(__fastcall*)(void*, float, float, float, float, float, float, float, float, float, float, char, char);
using LensPoseFn = void(__fastcall*)(void*, const float*);
using JitterFn = void(__fastcall*)(uint8_t*, float*, float*);

static uint8_t* ActiveView() {
    return g_activeViewPtr ? static_cast<uint8_t*>(*g_activeViewPtr) : nullptr;
}

static void CreateEyeImpl() {
    OffscreenDesc d{};
    d.name = kEyeName;
    d.nearZ = 0.1f;
    d.farZ = 100000.f;
    d.fovDegrees = 47.45f;
    d.width = g_createW;
    d.height = g_createH;
    d.format = 28;
    d.kind = g_createKind;
    d.unknown = -1;
    uint8_t* eye = reinterpret_cast<OffscreenCreateFn>(g_base + kOffscreenCreate.rva)(g_base + kManager, &d);
    Log("EYE created %p %ux%u kind %u", eye, d.width, d.height, d.kind);
    if (eye) {
        std::lock_guard<std::mutex> l(g_eyesLock);
        *reinterpret_cast<uint32_t*>(eye + 0x16cd4) = 0x3fff;  // the same passes as the main view
        if (g_eyes.empty()) g_eyeA = eye;
        else if (g_eyes.size() == 1) g_eyeB = eye;
        g_eyes.push_back(eye);
    }
}

// ---- flat screen or 3D world ----
// The title sits at the origin with a 39.43 degree lens. Anything else that lasts a second is treated as the world.
static std::atomic<bool> g_xrSession{false};
static void OfxrPacingUpdate();
static void OfxrApply();
static void OfxrPacingTick();
static void CreateEyeNow();
// A vendor: the game zooms onto the vendor's screen and holds. Lens 10.87 in a tester's log. A boss fight's zoom also went to
// 9 to 10, but moving, so it takes a very narrow lens and a held camera. Off in the menu means never.
static std::atomic<bool> g_vendorOn{true};
// A tester's GPU hang: a scripted ride opens with the game zoomed in, lens 10 to 20, and at the full headset view his RTX 5090 hangs on
// a draw, on two drivers. On the game's own camera it rides through. So zoomed cutscene shots use that camera on the room's screen.
// 0 zoomed shots, 1 all cutscenes, 2 never. Cause of the hang not known.
static std::atomic<int> g_cutsceneCamera{0};
static const size_t kCinematicTracks = 0x61d19d4;
static std::atomic<bool> g_vendorNow{false}, g_forceVendor{false};
// 0 off, 1 while aiming, 2 always.
static std::atomic<int> g_aimDot{1};
static float g_aimRoom[3];
static std::atomic<ULONGLONG> g_lastTrigger{0};
// 1 while the pause menu is up. Found by comparing .data, tools\\flag_watch.py. Beside the frame counter 0x6794fe8.
static const size_t kPausedFlag = 0x6794fd0;
// Resolution, percent of what OpenXR recommends. Read at launch and fixed for the session: g_resActive is what this launch
// uses, g_resNext what the ini now says for the next one. Changing it live would mean rebuilding the eye buffers.
static std::atomic<int> g_resActive{0}, g_resNext{100};
// The eye size for a percent: same rounding as ever, and scaled down to fit the runtime's largest image.
static void EyeSizeFor(int percent, int* outW, int* outH) {
    int w = 0, h = 0, maxW = 0, maxH = 0;
    XrRecommended(&w, &h);
    XrMaxEyeSize(&maxW, &maxH);
    double scale = percent / 100.0;
    if (w > 0 && maxW > 0 && w * scale > maxW) scale = static_cast<double>(maxW) / w;
    if (h > 0 && maxH > 0 && h * scale > maxH) scale = static_cast<double>(maxH) / h;
    *outW = static_cast<int>(w * scale + 7) & ~7;
    *outH = static_cast<int>(h * scale + 7) & ~7;
}
static int g_hudHoleIdle = 0;  // small hole for the keyboard and mouse centre dot when not aiming
// The game view's lens as the game set it (view +0x1c0, 16 floats). The mod may widen that view's lens for in-world prompts
// (FlatCameraWiden), so everything that reads the game's own field of view (title, vendor zoom, zoomed cutscenes, aiming)
// reads this copy, taken at each camera submit, not the view.
static float g_mainLensGame[16];
static std::atomic<bool> g_mainLensValid{false};
static const float* MainLens(const uint8_t* main) {
    return g_mainLensValid.load() ? g_mainLensGame : reinterpret_cast<const float*>(main + 0x1c0);
}
// Logging and counters that only help development. LabProbes=0 in the ini, or `probes 0`, turns them off.
static std::atomic<bool> g_labProbes{false};
static void UpdateMode() {
    uint8_t* main = ActiveView();
    bool world = false;
    if (main) {
        const float* cam = reinterpret_cast<const float*>(main);
        const float* proj = MainLens(main);
        const bool atOrigin = fabsf(cam[12]) + fabsf(cam[13]) + fabsf(cam[14]) < 1.0f;
        const double vfov = proj[5] != 0 ? 2.0 * atan(1.0 / fabs(proj[5])) * 57.29577951 : 0;
        // The title's fly-by holds one spot with a 33.3 degree lens.
        const float titleDist = fabsf(cam[12] + 17.55f) + fabsf(cam[13] - 39.476f) + fabsf(cam[14] + 223.651f);
        const bool titleSpot = titleDist < 1.0f || (titleDist < 12.0f && fabs(vfov - 33.30) < 0.02);
        // Frame to frame change of the game's camera, position and direction.
        static float lastCam[16];
        float moved = 0;
        for (int i = 0; i < 3; ++i) moved = (std::max)(moved, fabsf(cam[12 + i] - lastCam[12 + i]));
        for (int i = 8; i < 11; ++i) moved = (std::max)(moved, fabsf(cam[i] - lastCam[i]));
        memcpy(lastCam, cam, sizeof(lastCam));
        static int zoomHeld = 0, vendorOff = 0;
        const bool zoomed = vfov > 0 && vfov < 13.0;
        zoomHeld = zoomed && moved < 0.003f ? zoomHeld + 1 : 0;
        // The numbers the rule rests on, for checking it against a real vendor in a tester's next log.
        if (zoomed && g_labProbes) {
            static int zoomLog = 0;
            if (++zoomLog % 30 == 1) Log("VENDOR zoom lens %.2f moved %.5f held %d", vfov, moved, zoomHeld);
        }
        static bool vendor = false;
        static int cineOn = 0, cineOff = 0;
        static bool cine = false;
        const int cutsceneRule = g_cutsceneCamera.load();
        const bool inCutscene = *reinterpret_cast<int*>(g_base + kCinematicTracks) > 0;
        // Zoomed: starts under lens 25, holds until 30, so a shot does not flip back and forth.
        const bool wanted = inCutscene && (cutsceneRule == 1 || (cutsceneRule == 0 && vfov > 0 && vfov < (cine ? 30.0 : 25.0)));
        if (wanted) {
            ++cineOn;
            cineOff = 0;
        } else {
            ++cineOff;
            cineOn = 0;
        }
        // On at once: the hang can come within seconds of the zoom.
        if (cineOn >= 1) cine = true;
        if (cineOff >= 15) cine = false;
        if (g_forceVendor.load() || zoomHeld >= 8 || cine) {
            vendor = true;
            vendorOff = 0;
        } else if (!zoomed) {
            // The zoom going away ends it fast. A small wobble while still zoomed does not.
            if (++vendorOff >= 3) vendor = false;
        } else if (moved >= 0.05f) {
            if (++vendorOff >= 8) vendor = false;
        } else {
            vendorOff = 0;
        }
        vendor = vendor && g_vendorOn.load();
        if (vendor != g_vendorNow.load()) {
            Log("MODE vendor screen %s, lens %.2f", vendor ? "starts" : "ends", vfov);
            g_vendorNow = vendor;
            XrSetCinema(vendor);
            OfxrPacingUpdate();
        }
        // Only the title's own spots are flat. A rule on its 39.43 lens used to be here, and gameplay's aim zoom can pass through
        // that lens: a tester's log has it at 39.41, the flat screen came on, and no menu option could stop it.
        world = !atOrigin && !titleSpot;
        // Pause menu tabs move the game's camera to their own stages: the map at 0 200 0, armor and gadgets near 0 -1000 38.
        // Those pictures are drawn by the game's own view only, so the eyes showed black there (Steve, 1.2.1). While paused and
        // far from where play stopped, it is a menu stage: flat screen, showing the game's own picture.
        {
            static float playCam[3];
            static bool havePlayCam = false;
            const bool paused = *reinterpret_cast<int*>(g_base + kPausedFlag) != 0;
            if (!paused && world) {
                playCam[0] = cam[12];
                playCam[1] = cam[13];
                playCam[2] = cam[14];
                havePlayCam = true;
            }
            const float away = havePlayCam ? fabsf(cam[12] - playCam[0]) + fabsf(cam[13] - playCam[1]) + fabsf(cam[14] - playCam[2]) : 0.0f;
            const bool menuStage = paused && world && havePlayCam && away > 30.0f;
            static bool seenStage = false;
            if (menuStage != seenStage) {
                Log("MODE menu stage %s, camera %.2f %.2f %.2f, %.0f from play", menuStage ? "starts" : "ends", cam[12], cam[13], cam[14], away);
                seenStage = menuStage;
            }
            if (menuStage) world = false;
        }
        static bool seenWorld = false;
        if (world != seenWorld) {
            Log("MODE %s spot, camera %.2f %.2f %.2f lens %.2f", world ? "world" : "title", cam[12], cam[13], cam[14], vfov);
            seenWorld = world;
        }
    }
    OfxrPacingTick();
    static ULONGLONG since = 0;
    const ULONGLONG now = GetTickCount64();
    if (!world) {
        since = 0;
    } else if (!since) {
        since = now;
    }
    const bool wantEyes = world && now - since >= 1000;
    if (wantEyes && g_eyes.size() < 2) {
        CreateEyeNow();
        return;
    }
    if (wantEyes != g_xrEyes.load()) {
        Log("MODE %s", wantEyes ? "3D world" : "flat screen");
        std::lock_guard<std::mutex> l(g_eyesLock);
        for (uint8_t* eye : g_eyes) {
            // Flag bit 0 makes the engine skip an offscreen view: the eyes cost nothing on the flat screen.
            uint32_t& flags = *reinterpret_cast<uint32_t*>(eye + 0x16ccc);
            flags = wantEyes ? (flags & ~1u) : (flags | 1u);
        }
        g_haveCentre = wantEyes && g_haveCentre;
        g_xrEyes = wantEyes;
        OfxrPacingUpdate();
    }
}

static void CreateEyeNow() { CreateEyeImpl(); }

// ---- What fills memory: the whole system's commit, this process, and the card. Goes with the PERF lines. ----
// Lab probe: ID3D12Device::CreateHeap (vtable 28, +0xe0). Fable saw the game thread spend 1.5 to 2 ms a tick inside it on RigA.
// Counts calls, bytes and time per PERF report, and the game address that called it.
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_HEAP_DESC*, REFIID, void**);
static CreateHeapFn g_origCreateHeap;
static std::atomic<uint64_t> g_heapCalls{0}, g_heapBytes{0}, g_heapUs{0}, g_heapGameThread{0};
static std::mutex g_heapLock;
static std::map<size_t, uint32_t> g_heapCallers;
static uint64_t PerfNow();
static HRESULT STDMETHODCALLTYPE HookCreateHeap(ID3D12Device* d, const D3D12_HEAP_DESC* desc, REFIID riid, void** out) {
    const uint64_t t = PerfNow();
    const HRESULT r = g_origCreateHeap(d, desc, riid, out);
    g_heapUs += PerfNow() - t;
    ++g_heapCalls;
    if (desc) g_heapBytes += desc->SizeInBytes;
    extern std::atomic<DWORD> g_gameThreadIdPub;
    if (GetCurrentThreadId() == g_gameThreadIdPub.load()) ++g_heapGameThread;
    void* frames[8] = {};
    const USHORT n = RtlCaptureStackBackTrace(1, 8, frames, nullptr);
    size_t caller = 0;
    for (USHORT i = 0; i < n && !caller; ++i) {
        const uint8_t* a = static_cast<uint8_t*>(frames[i]);
        if (a >= g_base + g_textStart && a < g_base + g_textStart + g_textSize) caller = static_cast<size_t>(a - g_base);
    }
    std::lock_guard<std::mutex> l(g_heapLock);
    ++g_heapCallers[caller];
    return r;
}
static void InstallHeapProbe() {
    static bool done = false;
    if (done || !CaptureDevice()) return;
    done = true;
    void** vt = *reinterpret_cast<void***>(CaptureDevice());
    Log("HEAP probe %s", MH_StatusToString(MH_CreateHook(vt[28], reinterpret_cast<void*>(&HookCreateHeap), reinterpret_cast<void**>(&g_origCreateHeap))));
    MH_EnableHook(vt[28]);
}
static void LogHeaps(double frames) {
    std::string top;
    {
        std::lock_guard<std::mutex> l(g_heapLock);
        std::vector<std::pair<uint32_t, size_t>> v;
        for (const auto& e : g_heapCallers) v.push_back({e.second, e.first});
        std::sort(v.rbegin(), v.rend());
        for (size_t i = 0; i < v.size() && i < 5; ++i) {
            char b[40];
            sprintf_s(b, "%zx x%u ", v[i].second, v[i].first);
            top += b;
        }
        g_heapCallers.clear();
    }
    const uint64_t calls = g_heapCalls.exchange(0);
    Log("HEAP CreateHeap calls %llu (%.2f per frame, game thread %llu), %.1f MB, %.2f ms per frame; callers %s", (unsigned long long)calls,
        frames > 0 ? calls / frames : 0.0, (unsigned long long)g_heapGameThread.exchange(0), g_heapBytes.exchange(0) / 1048576.0,
        frames > 0 ? g_heapUs.exchange(0) / 1000.0 / frames : 0.0, top.c_str());
}

static void LogMemory() {
    if (g_labProbes) InstallHeapProbe();
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof(m);
    GlobalMemoryStatusEx(&m);
    PROCESS_MEMORY_COUNTERS_EX pc{};
    pc.cb = sizeof(pc);
    K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pc), sizeof(pc));
    static IDXGIAdapter3* adapter = nullptr;
    static bool tried = false;
    if (!tried && CaptureDevice()) {
        tried = true;
        const HMODULE d = LoadLibraryW(L"dxgi.dll");
        using CreateFn = HRESULT(WINAPI*)(REFIID, void**);
        const auto create = d ? reinterpret_cast<CreateFn>(GetProcAddress(d, "CreateDXGIFactory1")) : nullptr;
        IDXGIFactory4* factory = nullptr;
        if (create && SUCCEEDED(create(IID_PPV_ARGS(&factory))) && factory) {
            const LUID luid = static_cast<ID3D12Device*>(CaptureDevice())->GetAdapterLuid();
            factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
            factory->Release();
        }
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO local{};
    if (adapter) adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
    const auto mb = [](uint64_t b) { return static_cast<unsigned long long>(b / (1024 * 1024)); };
    Log("MEM system commit %llu of %llu MB, RAM free %llu of %llu MB; game private %llu, working set %llu MB; card %llu of %llu MB", mb(m.ullTotalPageFile - m.ullAvailPageFile), mb(m.ullTotalPageFile), mb(m.ullAvailPhys), mb(m.ullTotalPhys), mb(pc.PrivateUsage), mb(pc.WorkingSetSize), mb(local.CurrentUsage), mb(local.Budget));
}

// ---- Where the CPU time goes: every thread of the game, whole machine, at each PERF report. Lab probe. ----
static std::atomic<DWORD> g_gameThreadId{0}, g_presentThreadId{0}, g_topThreadId{0};
static void LogThreads() {
    static std::map<DWORD, uint64_t> last;
    static uint64_t lastWall = 0, lastBusy = 0, lastIdle = 0;
    FILETIME wallFt{};
    GetSystemTimeAsFileTime(&wallFt);
    const uint64_t wall = (static_cast<uint64_t>(wallFt.dwHighDateTime) << 32) | wallFt.dwLowDateTime;
    FILETIME idleFt{}, kernelFt{}, userFt{};
    GetSystemTimes(&idleFt, &kernelFt, &userFt);
    const auto u64 = [](const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    const uint64_t idle = u64(idleFt), busy = u64(kernelFt) + u64(userFt) - idle;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    std::vector<std::pair<uint64_t, DWORD>> delta;
    uint64_t total = 0;
    std::map<DWORD, uint64_t> now;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    const DWORD pid = GetCurrentProcessId();
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        FILETIME a, b, k, us;
        if (GetThreadTimes(h, &a, &b, &k, &us)) {
            const uint64_t t = u64(k) + u64(us);
            now[te.th32ThreadID] = t;
            auto it = last.find(te.th32ThreadID);
            if (it != last.end() && t >= it->second) {
                delta.push_back({t - it->second, te.th32ThreadID});
                total += t - it->second;
            }
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
    last.swap(now);
    const uint64_t span = wall - lastWall;
    const uint64_t sysBusy = busy - lastBusy, sysIdle = idle - lastIdle;
    const bool have = lastWall != 0 && span > 0;
    lastWall = wall;
    lastBusy = busy;
    lastIdle = idle;
    if (!have) return;
    std::sort(delta.rbegin(), delta.rend());
    for (const auto& d : delta) {
        if (d.second != g_gameThreadId.load()) {
            g_topThreadId = d.second;
            break;
        }
    }
    char line[300];
    int w = 0;
    const DWORD game = g_gameThreadId.load(), present = g_presentThreadId.load();
    for (size_t i = 0; i < delta.size() && i < 8 && w < 240; ++i) {
        const double pct = 100.0 * static_cast<double>(delta[i].first) / static_cast<double>(span);
        w += sprintf_s(line + w, sizeof(line) - w, "%s%.0f ", delta[i].second == game ? "game=" : delta[i].second == present ? "render=" : "", pct);
    }
    double gamePct = 0, presentPct = 0;
    for (const auto& d : delta) {
        const double pct = 100.0 * static_cast<double>(d.first) / static_cast<double>(span);
        if (d.second == game) gamePct = pct;
        if (d.second == present) presentPct = pct;
    }
    Log("CPU game thread %.0f%%, render thread %.0f%%, process %.2f cores, whole PC %.0f%% busy; top threads %s", gamePct, presentPct, static_cast<double>(total) / static_cast<double>(span), 100.0 * static_cast<double>(sysBusy) / static_cast<double>(sysBusy + sysIdle), line);
}

// ---- What the busiest thread is doing. Stops it briefly 40 times every 20 s and copies its instruction pointer and top of stack. ----
// Nothing is logged, allocated or locked while it is stopped: it could be holding the lock. Lab probe.
static std::wstring ModuleOf(uint64_t a, uint64_t* offset) {
    HMODULE m = nullptr;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a), &m) || !m) return L"";
    GetModuleFileNameW(m, path, MAX_PATH);
    *offset = a - reinterpret_cast<uint64_t>(m);
    const wchar_t* slash = wcsrchr(path, L'\\');
    return slash ? slash + 1 : path;
}
static DWORD WINAPI ThreadSampler(void*) {
    static uint8_t stackCopy[0x3000];
    using NtQueryFn = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
    const auto query = reinterpret_cast<NtQueryFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
    using DescFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    const auto description = reinterpret_cast<DescFn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription"));
    for (;;) {
        Sleep(20000);
        const DWORD tid = g_topThreadId.load();
        if (!g_labProbes.load() || !tid || tid == GetCurrentThreadId() || !g_xrEyes.load()) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
        if (!h) continue;
        uint64_t start = 0;
        if (query) query(h, 9, &start, sizeof(start), nullptr);
        std::wstring name;
        PWSTR raw = nullptr;
        if (description && SUCCEEDED(description(h, &raw)) && raw) {
            name = raw;
            LocalFree(raw);
        }
        std::map<std::wstring, int> where;
        std::map<uint64_t, int> frames;
        int got = 0;
        for (int i = 0; i < 40; ++i) {
            Sleep(25);
            CONTEXT c{};
            c.ContextFlags = CONTEXT_CONTROL;
            if (SuspendThread(h) == static_cast<DWORD>(-1)) break;
            const BOOL ok = GetThreadContext(h, &c);
            bool copied = false;
            if (ok) copied = SafeCopy(stackCopy, reinterpret_cast<void*>(c.Rsp), sizeof(stackCopy));
            ResumeThread(h);
            if (!ok) continue;
            ++got;
            uint64_t off = 0;
            std::wstring mod = ModuleOf(c.Rip, &off);
            ++where[mod.empty() ? L"?" : mod];
            // The nearest address in the game's own code says what it was doing for the game.
            const uint64_t lo = reinterpret_cast<uint64_t>(g_base) + g_textStart, hi = lo + g_textSize;
            uint64_t hit = c.Rip >= lo && c.Rip < hi ? c.Rip : 0;
            if (!hit && copied) {
                const uint64_t* words = reinterpret_cast<const uint64_t*>(stackCopy);
                for (size_t k = 0; k < sizeof(stackCopy) / 8 && !hit; ++k) {
                    if (words[k] >= lo && words[k] < hi) hit = words[k];
                }
            }
            if (hit) ++frames[(hit - reinterpret_cast<uint64_t>(g_base)) & ~0xffull];
        }
        CloseHandle(h);
        uint64_t startOff = 0;
        const std::wstring startMod = start ? ModuleOf(start, &startOff) : L"";
        char line[400];
        int w = 0;
        std::vector<std::pair<int, std::wstring>> wl;
        for (const auto& e : where) wl.push_back({e.second, e.first});
        std::sort(wl.rbegin(), wl.rend());
        for (size_t i = 0; i < wl.size() && i < 6; ++i) w += sprintf_s(line + w, sizeof(line) - w, "%ls %d, ", wl[i].second.c_str(), wl[i].first);
        Log("TOPTHREAD %lu name '%ls' start %ls+%llx, %d samples in: %s", tid, name.c_str(), startMod.c_str(), static_cast<unsigned long long>(startOff), got, line);
        w = 0;
        std::vector<std::pair<int, uint64_t>> fl;
        for (const auto& e : frames) fl.push_back({e.second, e.first});
        std::sort(fl.rbegin(), fl.rend());
        for (size_t i = 0; i < fl.size() && i < 10 && w < 340; ++i) w += sprintf_s(line + w, sizeof(line) - w, "%llx x%d, ", static_cast<unsigned long long>(fl[i].second), fl[i].first);
        Log("TOPTHREAD game code near: %s", line);
    }
}

// ---- Where a thread spends its frame: full call stacks, many samples. Lab probe, command "stacks game|render|top N". ----
// The stack is unwound while the thread is stopped, into fixed buffers, with no logging or allocation. Addresses are named
// after it runs again. Each sample also records how far into the game's tick it was taken.
static uint64_t PerfNow();
extern std::atomic<uint64_t> g_tickStartUs;
static std::atomic<int> g_stackWant{0}, g_stackWhich{0};
static constexpr int kStackDepth = 28;
struct StackSample {
    uint64_t at;
    int depth;
    uint64_t pc[kStackDepth];
};
static StackSample g_stackSamples[600];
static void UnwindStopped(CONTEXT c, StackSample* out) {
    out->depth = 0;
    for (int i = 0; i < kStackDepth && c.Rip; ++i) {
        out->pc[out->depth++] = c.Rip;
        DWORD64 imageBase = 0;
        PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &imageBase, nullptr);
        if (!f) {
            // A leaf function: the return address is on top of the stack.
            uint64_t ret = 0;
            if (!SafeCopy(&ret, reinterpret_cast<void*>(c.Rsp), 8)) break;
            c.Rip = ret;
            c.Rsp += 8;
            continue;
        }
        void* handlerData = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, c.Rip, f, &c, &handlerData, &establisher, nullptr);
    }
}
static std::string NameAddress(uint64_t a) {
    uint64_t off = 0;
    std::wstring m = ModuleOf(a, &off);
    if (m.empty()) {
        char b[32];
        sprintf_s(b, "?%llx", static_cast<unsigned long long>(a));
        return b;
    }
    std::string n(m.begin(), m.end());
    const size_t dot = n.rfind('.');
    if (dot != std::string::npos) n.resize(dot);
    if (n == "RiftApart") n = "G";
    char b[32];
    sprintf_s(b, "+%llx", static_cast<unsigned long long>(off));
    return n + b;
}
static std::atomic<bool> g_autoStacks{false};  // [Lab] AutoStacks: game then busiest thread, every 90 s in 3D
static DWORD WINAPI StackSampler(void*) {
    uint64_t nextAuto = GetTickCount64() + 90000;
    int autoStep = 0;
    for (;;) {
        Sleep(200);
        if (g_autoStacks.load() && g_xrEyes.load() && GetTickCount64() >= nextAuto && g_stackWant.load() == 0) {
            g_stackWhich = autoStep % 2 == 0 ? 0 : 2;
            g_stackWant = 300;
            nextAuto = GetTickCount64() + (autoStep % 2 == 0 ? 3000 : 87000);
            ++autoStep;
        }
        const int want = (std::min)(g_stackWant.exchange(0), static_cast<int>(sizeof(g_stackSamples) / sizeof(g_stackSamples[0])));
        if (want <= 0) continue;
        const int which = g_stackWhich.load();
        const DWORD tid = which == 1 ? g_presentThreadId.load() : which == 2 ? g_topThreadId.load() : g_gameThreadId.load();
        HANDLE h = tid && tid != GetCurrentThreadId() ? OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid) : nullptr;
        if (!h) {
            Log("STACKS no thread");
            continue;
        }
        int got = 0;
        const uint64_t t0 = PerfNow();
        for (int i = 0; i < want; ++i) {
            Sleep(2 + (i * 7) % 5);  // uneven spacing, so the samples do not lock onto the frame
            CONTEXT c{};
            c.ContextFlags = CONTEXT_FULL;
            if (SuspendThread(h) == static_cast<DWORD>(-1)) break;
            const uint64_t at = PerfNow() - g_tickStartUs.load();
            if (GetThreadContext(h, &c)) {
                g_stackSamples[got].at = at;
                UnwindStopped(c, &g_stackSamples[got]);
                ++got;
            }
            ResumeThread(h);
        }
        CloseHandle(h);
        Log("STACKS %s thread %lu, %d samples over %.1f s", which == 1 ? "render" : which == 2 ? "top" : "game", tid, got, static_cast<double>(PerfNow() - t0) / 1e6);
        for (int i = 0; i < got; ++i) {
            std::string line;
            for (int k = 0; k < g_stackSamples[i].depth; ++k) line += NameAddress(g_stackSamples[i].pc[k]) + " ";
            Log("STK %llu %s", static_cast<unsigned long long>(g_stackSamples[i].at), line.c_str());
        }
        Log("STACKS done");
    }
}

// ---- When the GPU hangs: D3D12's own recorder says which command list and which operation it stopped in. ----
// Must be turned on before the game makes its device. DeviceDiagnostics=0 in the ini turns it off.
static void DredEnable() {
    const HMODULE d = LoadLibraryW(L"d3d12.dll");
    using GetFn = HRESULT(WINAPI*)(REFIID, void**);
    const auto get = d ? reinterpret_cast<GetFn>(GetProcAddress(d, "D3D12GetDebugInterface")) : nullptr;
    ID3D12DeviceRemovedExtendedDataSettings* settings = nullptr;
    if (get && SUCCEEDED(get(IID_PPV_ARGS(&settings))) && settings) {
        settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings->Release();
        Log("DRED on");
        char cpu[128] = {};
        DWORD size = sizeof(cpu);
        if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString", RRF_RT_REG_SZ, nullptr, cpu, &size) == ERROR_SUCCESS) Log("CPU %s, %u logical", cpu, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    } else {
        Log("DRED not available");
    }
}
static void DredReport(ID3D12Device* device, HRESULT why) {
    Log("DRED device removed %08lx, camera below", static_cast<unsigned long>(why));
    LogView();
    ID3D12DeviceRemovedExtendedData* dred = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dred))) || !dred) {
        Log("DRED no data");
        return;
    }
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT out{};
    if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&out))) {
        int shown = 0;
        for (const D3D12_AUTO_BREADCRUMB_NODE* n = out.pHeadAutoBreadcrumbNode; n && shown < 12; n = n->pNext) {
            const UINT32 last = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
            if (last >= n->BreadcrumbCount) continue;  // this list finished
            ++shown;
            Log("DRED unfinished list %p queue %p, %ls / %ls, done %u of %u", n->pCommandList, n->pCommandQueue, n->pCommandListDebugNameW ? n->pCommandListDebugNameW : L"", n->pCommandQueueDebugNameW ? n->pCommandQueueDebugNameW : L"", last, n->BreadcrumbCount);
            char ops[300];
            int w = 0;
            for (UINT32 i = last > 6 ? last - 6 : 0; i < n->BreadcrumbCount && i < last + 8 && w < 280; ++i) w += sprintf_s(ops + w, sizeof(ops) - w, i == last ? "[%d] " : "%d ", static_cast<int>(n->pCommandHistory[i]));
            Log("DRED  operations, [next]: %s", ops);
        }
        Log("DRED %d lists unfinished", shown);
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&fault))) {
        Log("DRED page fault at %llx", static_cast<unsigned long long>(fault.PageFaultVA));
        int shown = 0;
        for (const D3D12_DRED_ALLOCATION_NODE* n = fault.pHeadExistingAllocationNode; n && shown < 6; n = n->pNext, ++shown) Log("DRED  existing %s type %d", n->ObjectNameA ? n->ObjectNameA : "", static_cast<int>(n->AllocationType));
        shown = 0;
        for (const D3D12_DRED_ALLOCATION_NODE* n = fault.pHeadRecentFreedAllocationNode; n && shown < 6; n = n->pNext, ++shown) Log("DRED  freed %s type %d", n->ObjectNameA ? n->ObjectNameA : "", static_cast<int>(n->AllocationType));
    }
    dred->Release();
}
static DWORD WINAPI DredWatch(void*) {
    for (;;) {
        Sleep(500);
        auto* device = static_cast<ID3D12Device*>(CaptureDevice());
        if (!device) continue;
        const HRESULT why = device->GetDeviceRemovedReason();
        if (FAILED(why)) {
            DredReport(device, why);
            return 0;
        }
    }
}

// ---- timing probe, game thread, reset every report ----
static uint64_t PerfNow() {
    static const double toUs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1e6 / static_cast<double>(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<uint64_t>(static_cast<double>(c.QuadPart) * toUs);
}
static std::atomic<uint64_t> g_usFrame{0}, g_usPace{0}, g_usOffscreen{0}, g_usEyeSubmit{0}, g_usMainSubmit{0}, g_usGamePart{0}, g_perfFrames{0};
std::atomic<uint64_t> g_tickStartUs{0};
std::atomic<DWORD> g_gameThreadIdPub{0};
static void __fastcall HookRenderAll() {
    SeqNote('T');
    ++g_frames;
    g_gameThreadId = GetCurrentThreadId();
    g_gameThreadIdPub = GetCurrentThreadId();
    g_tickStartUs = PerfNow();
    {
        // Whole frame: from one arrival here to the next.
        static uint64_t last = 0;
        const uint64_t nowUs = PerfNow();
        if (last) {
            g_usFrame += nowUs - last;
            ++g_perfFrames;
        }
        last = nowUs;
    }
    {
        const uint64_t t = PerfNow();
        if (g_xrSession && g_pace) XrPaceWait();
        g_usPace += PerfNow() - t;
    }
    if (g_xrSession) UpdateMode();
    if (g_wantCreate.exchange(0)) CreateEyeNow();
    {
        // Moved below: placeholder kept empty.
    }
    if (false) {
        OffscreenDesc d{};
        d.name = kEyeName;
        d.nearZ = 0.1f;
        d.farZ = 100000.f;
        d.fovDegrees = 47.45f;
        d.width = g_createW;
        d.height = g_createH;
        d.format = 28;
        d.kind = g_createKind;
        d.unknown = -1;
        uint8_t* eye = reinterpret_cast<OffscreenCreateFn>(g_base + kOffscreenCreate.rva)(g_base + kManager, &d);
        Log("EYE created %p %ux%u kind %u", eye, d.width, d.height, d.kind);
        if (eye) {
            std::lock_guard<std::mutex> l(g_eyesLock);
            if (g_eyes.empty()) g_eyeA = eye;
            else if (g_eyes.size() == 1) g_eyeB = eye;
            g_eyes.push_back(eye);
        }
    }
    if (g_copyCamera) {
        if (uint8_t* main = ActiveView()) {
            std::lock_guard<std::mutex> l(g_eyesLock);
            for (uint8_t* eye : g_eyes) g_origCameraSubmit(eye, main);
        }
    }
    if (g_xrEyes) {
        if (uint8_t* main = ActiveView()) {
            XrEyePose eye[2];
            std::lock_guard<std::mutex> l(g_eyesLock);
            if (g_eyes.size() >= 2 && XrLocate(eye)) {
                if (!g_haveCentre || g_wantRecenter.exchange(false) || XrTakeSpaceRecenter()) {
                    // Centre: the head's position and yaw now become the game camera's.
                    const float cx = (eye[0].px + eye[1].px) * 0.5f, cy = (eye[0].py + eye[1].py) * 0.5f, cz = (eye[0].pz + eye[1].pz) * 0.5f;
                    g_centre[0] = cx;
                    g_centre[1] = cy;
                    g_centre[2] = cz;
                    const float fx = -2 * (eye[0].qx * eye[0].qz + eye[0].qw * eye[0].qy), fz = -(1 - 2 * (eye[0].qx * eye[0].qx + eye[0].qy * eye[0].qy));
                    g_centreYaw = atan2f(-fx, -fz);
                    g_haveCentre = true;
                    Log("XR eye0 q %.3f %.3f %.3f %.3f p %.3f %.3f %.3f tan L %.3f R %.3f U %.3f D %.3f", eye[0].qx, eye[0].qy, eye[0].qz, eye[0].qw, eye[0].px, eye[0].py, eye[0].pz, eye[0].tanLeft, eye[0].tanRight, eye[0].tanUp, eye[0].tanDown);
                    Log("XR eye1 q %.3f %.3f %.3f %.3f p %.3f %.3f %.3f tan L %.3f R %.3f U %.3f D %.3f", eye[1].qx, eye[1].qy, eye[1].qz, eye[1].qw, eye[1].px, eye[1].py, eye[1].pz, eye[1].tanLeft, eye[1].tanRight, eye[1].tanUp, eye[1].tanDown);
                    Log("XR centred at %.3f %.3f %.3f yaw %.3f", cx, cy, cz, g_centreYaw);
                }
                float cam[16];
                memcpy(cam, main, sizeof(cam));
                const int levelMode = g_levelCamera.load();
                if (levelMode != 0) {
                    // A solid, level world: keep only the direction the camera faces. Its pitch and roll never reach the head.
                    float fx = cam[8], fz = cam[10];
                    const float len = sqrtf(fx * fx + fz * fz);
                    if (len > 0.05f) {
                        fx /= len;
                        fz /= len;
                        g_lastFacing[0] = fx;
                        g_lastFacing[1] = fz;
                    } else {
                        fx = g_lastFacing[0];
                        fz = g_lastFacing[1];
                    }
                    const float level[12] = {-fz, 0, fx, 0, 0, -1, 0, 0, fx, 0, fz, 0};
                    // Auto: the camera's right row leaving level means gravity is sideways. Follow the camera there, smoothly.
                    const float lean = fabsf(cam[1]);
                    static bool leaning = false;
                    if (levelMode == 2) {
                        if (lean > 0.35f) leaning = true;
                        else if (lean < 0.15f) leaning = false;
                    } else {
                        leaning = false;
                    }
                    g_levelBlend = std::clamp(g_levelBlend + (leaning ? 1.0f : -1.0f) / 45.0f, 0.0f, 1.0f);
                    float rows[12];
                    for (int i = 0; i < 12; ++i) rows[i] = level[i] + (cam[i] - level[i]) * g_levelBlend;
                    // Square the rows up again: forward, then right against it, then down from both.
                    float* F = rows + 8;
                    float n = sqrtf(F[0] * F[0] + F[1] * F[1] + F[2] * F[2]);
                    for (int i = 0; i < 3; ++i) F[i] /= n;
                    float* R = rows;
                    const float dot = R[0] * F[0] + R[1] * F[1] + R[2] * F[2];
                    for (int i = 0; i < 3; ++i) R[i] -= F[i] * dot;
                    n = sqrtf(R[0] * R[0] + R[1] * R[1] + R[2] * R[2]);
                    for (int i = 0; i < 3; ++i) R[i] /= n;
                    float* D = rows + 4;
                    D[0] = F[1] * R[2] - F[2] * R[1];
                    D[1] = F[2] * R[0] - F[0] * R[2];
                    D[2] = F[0] * R[1] - F[1] * R[0];
                    memcpy(cam, rows, sizeof(rows));
                }
                const float nearZ = *reinterpret_cast<float*>(main + 0x3f8), farZ = *reinterpret_cast<float*>(main + 0x3fc);
                {
                    // The game aims along its camera's forward row. In the room: undo the level frame, then the centring.
                    const float* real = reinterpret_cast<const float*>(main);
                    const float d0 = real[8], d1 = real[9], d2 = real[10];
                    const float vx = d0 * cam[0] + d1 * cam[1] + d2 * cam[2];
                    const float vy = -(d0 * cam[4] + d1 * cam[5] + d2 * cam[6]);
                    const float vz = -(d0 * cam[8] + d1 * cam[9] + d2 * cam[10]);
                    const float yc = cosf(-g_centreYaw), ys = sinf(-g_centreYaw);
                    const float room[3] = {yc * vx - ys * vz, vy, ys * vx + yc * vz};
                    const float* lensNow = MainLens(main);
                    const double lens = lensNow[5] != 0 ? 2.0 * atan(1.0 / fabs(lensNow[5])) * 57.29577951 : 0;
                    // Aiming lens, or a trigger touched in the last two seconds: the game's reticle is up.
                    const bool aiming = fabs(lens - 32.64) < 0.5 || GetTickCount64() - g_lastTrigger.load() < 2000;
                    const int dot = g_aimDot.load();
                    const bool dotOn = !g_vendorNow && (dot == 2 || (dot == 1 && aiming));
                    XrSetAimDot(dotOn ? room : nullptr, g_centre);
                    // Paused or in a cutscene the HUD image holds menus: otherwise the game's reticle never shows, aiming or not.
                    // With a gamepad the game shows no reticle unless aiming (Steve's HUD snapshots 100045 and 124951); the centre
                    // dot seen on RigB is the keyboard and mouse one. So the hole is cut while aiming only, and prompts next to
                    // Ratchet, near the middle, stay whole. HudHoleIdle=1 in the ini brings back a small hole for that dot.
                    XrSetHudHole(!(g_reticleHooked.load() && g_reticleMode.load() == 7) && !g_vendorNow && dot != 0 && *reinterpret_cast<int*>(g_base + kPausedFlag) == 0 ? (aiming ? 2 : g_hudHoleIdle) : 0);
                    g_aimRoom[0] = room[0];
                    g_aimRoom[1] = room[1];
                    g_aimRoom[2] = room[2];
                }
                float jx = 0, jy = 0;
                reinterpret_cast<JitterFn>(g_base + kJitter.rva)(main, &jx, &jy);
                // Flag bit 0 makes the engine skip an offscreen view. The skipped eye also gets no new camera, so its
                // motion vectors still run from the tick it was last drawn.
                const bool alternate = g_alternateSetting.load() && !g_vendorNow.load();
                static int freshEye = 0;
                if (alternate) freshEye ^= 1;
                if (alternate != g_alternateNow.load()) {
                    g_alternateNow = alternate;
                    XrSetAlternate(alternate);
                    Log("MODE alternate eye %s", alternate ? "on" : "off");
                    OfxrApply();
                }
                for (int fe = 0; fe < 2; ++fe) {
                    uint32_t& flags = *reinterpret_cast<uint32_t*>(g_eyes[fe] + 0x16ccc);
                    flags = alternate && fe != freshEye ? (flags | 1u) : (flags & ~1u);
                }
                {
                    // The game scales jitter by the size at +0x448, +0x44c: one pixel of the flat view, not of an eye.
                    const int mode = g_eyeJitter.load();
                    const float mw = *reinterpret_cast<float*>(main + 0x448), mh = *reinterpret_cast<float*>(main + 0x44c);
                    if (mode == 0) {
                        jx = 0;
                        jy = 0;
                    } else if (mode == 1 && g_eyeRenderW.load() && g_eyeRenderH.load() && mw > 0 && mh > 0) {
                        jx *= mw / static_cast<float>(g_eyeRenderW.load());
                        jy *= mh / static_cast<float>(g_eyeRenderH.load());
                    }
                }
                const float cy = cosf(-g_centreYaw), sy = sinf(-g_centreYaw);
                const float scale = g_worldScale.load();
                alignas(16) static uint8_t desc[0x600];
                for (int e = 0; e < 2; ++e) {
                    const XrEyePose& p = eye[e];
                    // Head axes in LOCAL space from the quaternion.
                    const float x = p.qx, y = p.qy, z = p.qz, w = p.qw;
                    const float ax[3][3] = {
                        {1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y)},
                        {2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x)},
                        {2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y)}};
                    const float dp[3] = {p.px - g_centre[0], p.py - g_centre[1], p.pz - g_centre[2]};
                    // Recentre around up, then: ref x = camera right, ref y = camera up (minus row 1), ref z = camera back (minus row 2).
                    auto toWorld = [&](const float v[3], float out[3]) {
                        const float vx = cy * v[0] + sy * v[2], vz = -sy * v[0] + cy * v[2];
                        for (int i = 0; i < 3; ++i) out[i] = vx * cam[i] - v[1] * cam[4 + i] - vz * cam[8 + i];
                    };
                    float eyePose[16] = {};
                    float right[3], up[3], back[3], offset[3];
                    toWorld(ax[0], right);
                    toWorld(ax[1], up);
                    toWorld(ax[2], back);
                    toWorld(dp, offset);
                    for (int i = 0; i < 3; ++i) {
                        eyePose[i] = right[i];
                        eyePose[4 + i] = -up[i];
                        eyePose[8 + i] = -back[i];
                        eyePose[12 + i] = cam[12 + i] + offset[i] * scale;
                    }
                    eyePose[15] = 1;
                    XrTagEyeCamera(e, right, up, back, eyePose + 12, p.tanLeft, p.tanRight, p.tanUp, p.tanDown, nearZ);
                    if (alternate && e != freshEye) continue;
                    XrTagPose(e, eyePose + 12);
                    const bool fix = g_lensFix.load();
                    if (g_vendorNow) {
                        // The game's own camera and framing, both eyes the same: that screen is close. The head does not move it.
                        memcpy(eyePose, main, sizeof(eyePose));
                        XrTagPose(e, eyePose + 12);
                        // Width as the game has it; height fills the eye image, of which the middle 16 by 9 band is shown.
                        const float* noJitter = MainLens(main);
                        const float tanX = 1.0f / fabsf(noJitter[0]);
                        const float tanY = tanX * static_cast<float>(g_forceH) / static_cast<float>(g_forceW);
                        reinterpret_cast<LensPerspFn>(g_base + kLensPersp.rva)(desc, nearZ, farZ, -tanX, tanX, -tanY, tanY, 0, 0, jx, jy, 0, 0);
                    } else {
                    reinterpret_cast<LensPerspFn>(g_base + kLensPersp.rva)(desc, nearZ, farZ, p.tanLeft, p.tanRight, fix ? -p.tanUp : p.tanDown, fix ? -p.tanDown : p.tanUp, 0, 0, jx, jy, 0, 0);
                    }
                    reinterpret_cast<LensPoseFn>(g_base + kLensPose.rva)(desc, eyePose);
                    g_origCameraSubmit(g_eyes[e], desc);
                }
            }
        }
    }
    if (g_stereo) {
        if (uint8_t* main = ActiveView()) {
            std::lock_guard<std::mutex> l(g_eyesLock);
            if (g_eyes.size() >= 2) {
                float pose[16];
                memcpy(pose, main, sizeof(pose));
                const float* noJitter = MainLens(main);
                const float tanX = 1.0f / fabsf(noJitter[0]), tanY = 1.0f / fabsf(noJitter[5]);
                const float nearZ = *reinterpret_cast<float*>(main + 0x3f8), farZ = *reinterpret_cast<float*>(main + 0x3fc);
                float jx = 0, jy = 0;
                reinterpret_cast<JitterFn>(g_base + kJitter.rva)(main, &jx, &jy);  // one phase for the pair
                const float half = g_ipd.load() * 0.5f;
                alignas(16) static uint8_t desc[0x600];
                for (int e = 0; e < 2; ++e) {
                    float eyePose[16];
                    memcpy(eyePose, pose, sizeof(pose));
                    const float side = e == 0 ? -half : half;
                    for (int i = 0; i < 3; ++i) eyePose[12 + i] += pose[i] * side;
                    reinterpret_cast<LensPerspFn>(g_base + kLensPersp.rva)(desc, nearZ, farZ, -tanX, tanX, -tanY, tanY, 0, 0, jx, jy, 0, 0);
                    reinterpret_cast<LensPoseFn>(g_base + kLensPose.rva)(desc, eyePose);
                    g_origCameraSubmit(g_eyes[e], desc);
                }
            }
        }
    }
    {
        const uint64_t t = PerfNow();
        g_origRenderAll();
        g_usOffscreen += PerfNow() - t;
    }
}

// ---- pass queue: what each view asks the renderer to do. Lab log, and a list of passes an eye leaves out. ----
using PassQueueFn = int64_t(__fastcall*)(void*, int64_t, int64_t, int64_t);
static PassQueueFn g_origPassQueue;
// ---- Each model of each view goes through here. ----
// The HUD is a real model in the world, models/ui/playerhudrtt, placed by the game near its camera. In the game's own view
// it lands in the UI overlay. In an offscreen view it lands in the picture, 20 units out, with bloom: the doubled HUD.
// So the eyes leave out every model under models/ui. The context's +8 is the view it works for.
// 1.2.2: only the HUD model is left out. Leaving out every models/ui model also hid in-world screens drawn as UI models, such
// as the Battleplex console's menu (black screen in both eyes, Steve 2026-11-11). 0 keep all, 1 HUD only (default), 2 all ui.
static std::atomic<int> g_eyeDropUi{1};
static const char kHudModel[] = "playerhud";
using ModelQueueFn = void(__fastcall*)(uint8_t*, uint8_t*, char);
static ModelQueueFn g_origModelQueue;
static const char kUiModels[] = "models\x5cui\x5c";
static std::atomic<int> g_modelNames{0};  // lab: log each model name the eyes queue, once
static std::atomic<uint32_t> g_modelNamesCap{4000};
static std::mutex g_modelDropLock;
static std::vector<std::string> g_modelDrop;  // lab: eyes leave out models whose path contains one of these
static std::atomic<bool> g_modelDropAny{false};
static void __fastcall HookModelQueue(uint8_t* ctx, uint8_t* inst, char flag) {
    const uint8_t* const view = *reinterpret_cast<uint8_t* const*>(ctx + 8);
    const int drop = g_eyeDropUi.load();
    if (g_modelDropAny.load() && (view == g_eyeA.load() || view == g_eyeB.load())) {
        const uint8_t* const model = *reinterpret_cast<uint8_t* const*>(inst + 0x88);
        const char* const name = model ? *reinterpret_cast<const char* const*>(model + 0x10) : nullptr;
        if (name) {
            std::lock_guard<std::mutex> l(g_modelDropLock);
            for (const std::string& s : g_modelDrop)
                if (strstr(name, s.c_str())) return;
        }
    }
    if (g_modelNames.load() && (view == g_eyeA.load() || view == g_eyeB.load())) {
        const uint8_t* const model = *reinterpret_cast<uint8_t* const*>(inst + 0x88);
        const char* const name = model ? *reinterpret_cast<const char* const*>(model + 0x10) : nullptr;
        if (name) {
            static std::mutex m;
            static std::set<std::string> seen;
            std::lock_guard<std::mutex> l(m);
            if (seen.size() < g_modelNamesCap.load() && seen.insert(name).second) Log("MODELNAME %s", name);
        }
    }
    if ((view == g_eyeA.load() || view == g_eyeB.load()) && drop) {
        const uint8_t* const model = *reinterpret_cast<uint8_t* const*>(inst + 0x88);
        const char* const name = model ? *reinterpret_cast<const char* const*>(model + 0x10) : nullptr;
        if (name && memcmp(name, kUiModels, sizeof(kUiModels) - 1) == 0) {
            const bool hud = strstr(name, kHudModel) != nullptr;
            {
                static std::mutex m;
                static std::set<std::string> seen;
                std::lock_guard<std::mutex> l(m);
                if (seen.size() < 60 && seen.insert(name).second) Log("EYEUI model %s: %s in the eyes", name, drop == 2 || hud ? "left out" : "kept");
            }
            if (drop == 2 || hud) return;
        }
    }
    g_origModelQueue(ctx, inst, flag);
}

// ---- Pass queue 0x1215870 (build 67 probe, back in 1.3.1 for the heat haze): which passes an eye queues, and a lab skip list.
// The bucket lives inside the view, so its address says which view queues.
static std::atomic<int> g_passLog{0};
static std::atomic<uint64_t> g_passSkipBits[4];
static int64_t __fastcall HookPassQueue(void* bucket, int64_t idWide, int64_t a, int64_t b) {
    const int id = static_cast<int>(idWide);
    const auto at = reinterpret_cast<uint8_t*>(bucket);
    uint8_t* const e0 = g_eyeA.load();
    uint8_t* const e1 = g_eyeB.load();
    const size_t span = 0x17000;
    const bool eye = (e0 && at >= e0 && at < e0 + span) || (e1 && at >= e1 && at < e1 + span);
    if (eye && g_passLog.load()) {
        static std::mutex m;
        static std::set<int> seen;
        std::lock_guard<std::mutex> l(m);
        if (seen.insert(id).second) Log("PASSQ eye id %#x off %zx from %zx", id, static_cast<size_t>(at - (e0 && at >= e0 && at < e0 + span ? e0 : e1)), static_cast<size_t>(reinterpret_cast<uint8_t*>(_ReturnAddress()) - g_base));
    }
    if (eye && id >= 0 && id < 256 && (g_passSkipBits[id / 64].load() >> (id % 64) & 1)) return 0;
    return g_origPassQueue(bucket, idWide, a, b);
}

// ---- Visual effects: 0x139dc80(effect, item, sort slot, view, x) queues one effect draw into the VFX pass 0x49 (and 0x86, 0x47).
// Lab probe for the heat haze (2026-11-14): list the effects the eyes draw, with any strings found near them, and skip by number.
using VfxQueueFn = void(__fastcall*)(uint8_t*, uint8_t*, int, uint8_t*, void*);
static VfxQueueFn g_origVfxQueue;
static std::atomic<int> g_vfxLog{0};
static std::mutex g_vfxLock;
static std::vector<const uint8_t*> g_vfxSeen;
static std::atomic<uint64_t> g_vfxSkipBits[4];
static std::atomic<int> g_vfxSkipSlot{-1}, g_vfxSkipType{-1};  // lab: skip effects by sort slot, by type byte fx+0x17a
static std::atomic<uint32_t> g_vfxSkipF60{0};                    // lab: skip effects whose item+0x48 -> +0x60 has any of these bits
// Heat Distortion Effect (Options tab, `HeatDistortion` in the ini, 0 by default: the effect is left out of the eyes). The game's heat
// shimmer, for example over Blizar Prime's lava, comes from effects whose item+0x48 -> +0x60 has bit 0x1000. Found 2026-11-14 on RigB in
// Steve's save: leaving them out takes the background's frame to frame change from 11 to 12 levels to 3 to 6, and the picture differs
// no more than two frames of normal animation do; the purple crystal glow and light shafts stay.
static const uint32_t kHeatDistortionBit = 0x1000;
static std::atomic<int> g_heatEffect{0};
static std::atomic<uint64_t> g_heatLeftOut{0};
static bool PrintableAt(const uint8_t* p, char* out, size_t n) {
    char buf[64] = {};
    if (!SafeCopy(buf, p, sizeof(buf) - 1)) return false;
    size_t len = 0;
    while (len < sizeof(buf) - 1 && buf[len] >= 0x20 && buf[len] < 0x7f) ++len;
    if (len < 6 || buf[len] != 0) return false;
    strncpy_s(out, n, buf, _TRUNCATE);
    return true;
}
static void VfxDescribe(const uint8_t* fx, const uint8_t* item, int idx, int slot) {
    uint64_t q[0x30] = {};
    SafeCopy(q, fx, sizeof(q));
    std::string names;
    for (int i = 0; i < 0x30 && names.size() < 300; ++i) {
        const uint64_t v = q[i];
        if (v < 0x10000 || v > 0x7fffffffffff) continue;
        char s[64];
        if (PrintableAt(reinterpret_cast<const uint8_t*>(v), s, sizeof(s))) names += " +" + std::to_string(i * 8) + "=" + s;
        else {
            uint64_t inner[8] = {};
            if (SafeCopy(inner, reinterpret_cast<const void*>(v), sizeof(inner)))
                for (int j = 0; j < 8; ++j)
                    if (inner[j] > 0x10000 && inner[j] < 0x7fffffffffff && PrintableAt(reinterpret_cast<const uint8_t*>(inner[j]), s, sizeof(s)))
                        names += " +" + std::to_string(i * 8) + "/" + std::to_string(j * 8) + "=" + s;
        }
    }
    uint32_t itemFlags = 0;
    const uint8_t* i48 = nullptr;
    SafeCopy(&i48, item + 0x48, sizeof(i48));
    if (i48) SafeCopy(&itemFlags, i48 + 0x60, sizeof(itemFlags));
    Log("VFX %d fx %p flags18 %llx b17a %u slot %d item0 %x item48+60 %x vt %llx%s", idx, fx, static_cast<unsigned long long>(q[3]), fx[0x17a],
        slot, *reinterpret_cast<const uint32_t*>(item), itemFlags, static_cast<unsigned long long>(q[0] - reinterpret_cast<uint64_t>(g_base)), names.c_str());
}
static void __fastcall HookVfxQueue(uint8_t* fx, uint8_t* item, int slot, uint8_t* view, void* x) {
    if (view && (view == g_eyeA.load() || view == g_eyeB.load())) {
        if (g_vfxSkipSlot.load() == slot) return;
        if (g_vfxSkipType.load() >= 0 && fx[0x17a] == g_vfxSkipType.load()) return;
        const uint32_t m = g_vfxSkipF60.load() | (g_heatEffect.load() ? 0u : kHeatDistortionBit);
        if (m) {
            const uint8_t* i48 = *reinterpret_cast<uint8_t* const*>(item + 0x48);
            const uint32_t f = i48 ? *reinterpret_cast<const uint32_t*>(i48 + 0x60) : 0;
            if (f & m) {
                if ((f & kHeatDistortionBit) && g_heatLeftOut.fetch_add(1) == 0) Log("HEAT distortion effect left out of the eyes (setting Off)");
                return;
            }
        }
    }
    if (view && (view == g_eyeA.load() || view == g_eyeB.load()) && (g_vfxLog.load() || g_vfxSkipBits[0] | g_vfxSkipBits[1] | g_vfxSkipBits[2] | g_vfxSkipBits[3])) {
        int idx = -1;
        {
            std::lock_guard<std::mutex> l(g_vfxLock);
            for (size_t i = 0; i < g_vfxSeen.size(); ++i)
                if (g_vfxSeen[i] == fx) { idx = static_cast<int>(i); break; }
            if (idx < 0 && g_vfxSeen.size() < 256) {
                idx = static_cast<int>(g_vfxSeen.size());
                g_vfxSeen.push_back(fx);
                if (g_vfxLog.load()) VfxDescribe(fx, item, idx, slot);
            }
        }
        if (idx >= 0 && (g_vfxSkipBits[idx / 64].load() >> (idx % 64) & 1)) return;
    }
    g_origVfxQueue(fx, item, slot, view, x);
}

// Resting the flat view: the scene submit returns at once when view +0x11d8 is clear. Set again when not resting.
static std::atomic<bool> g_restFlat{false};
static std::atomic<int> g_skipMain{4};
static std::atomic<bool> g_mainEveryOverride{false};  // lab
static std::atomic<uint32_t> g_mainMask{0}, g_mainMaskSeen{0};  // lab: 0 leaves the game's own pass mask
static std::atomic<int> g_lumFrom{0};
// How the game's own view runs. It has to run every frame: brought back after a skipped frame, the engine drops that whole frame
// (no tone map, no Present). Light keeps only the passes the HUD needs: 0x400 reaches the tone map, 0x1 draws the HUD pieces.
// That view then has no picture to measure, so the eyes take exposure from the left eye. Menus still get the whole view.
static const uint32_t kMainMaskLight = 0x401;
static std::atomic<int> g_hudView{0};  // 0 light, 1 full, 2 never
static void ApplyHudView() {
    const int v = g_hudView.load();
    g_skipMain = v == 2 ? 1 : 0;
    g_mainMask = v == 0 ? kMainMaskLight : 0;
    g_lumFrom = v == 1 ? 0 : 2;
}
static std::atomic<uint64_t> g_mainSkipped{0};
static std::atomic<bool> g_eyeDefer{false}, g_eyeShare{false};
// "RenderHandlerFinalizeQueries" (0x1227c50, the game's own name in its timeout message). On the render handler's job thread,
// for a list of items: GetData on each item's GPU query (vtable +0xe8 of the device wrapper at 0x6745b20, flag 1, 8 bytes),
// spinning with pause until each is ready, then storing the result as an int at +0x14 of the item's +0x30 record and
// setting bits 1 and 4 at +0x1e. Lab: time it. g_queryNoSpin asks once and leaves unready items for a later frame.
using FinalizeFn = void(__fastcall*)(int64_t, uint32_t);
static FinalizeFn g_origFinalize;
static std::atomic<uint64_t> g_usFinalize{0}, g_finalizeCalls{0}, g_finalizeItems{0}, g_finalizeNotReady{0};
static std::atomic<bool> g_queryNoSpin{false};
static std::atomic<int> g_queryDump{0};
// 0 the game's own wait. 1 deferred: flush as the game does, ask each query once, keep the ones not ready with the call count, and
// ask those first on later calls; after 6 calls they are dropped (the game reissues them). g_queryNoSpin (lab) is the old ask-once.
static std::atomic<int> g_queryMode{0};
struct PendingQuery {
    uint8_t* rec;
    void* query;
    uint64_t call;
};
static std::vector<PendingQuery> g_pendingQueries;
static uint64_t g_finalizeCall = 0;
static std::atomic<uint64_t> g_deferLate{0}, g_deferDropped{0}, g_deferPending{0};
// Lab: what the query items are. Up to 60 items of one call: record words, the value, and any text the words point at.
static void DumpQueryItems(int64_t list, uint32_t count) {
    Log("QDUMP call with %u items, list %llx", count, static_cast<unsigned long long>(list));
    for (uint32_t i = 0; i < count && i < 60; ++i) {
        uint64_t pair[2] = {};
        SafeCopy(pair, reinterpret_cast<void*>(list + 8 + 16 * i - 8), 16);
        uint8_t* item = nullptr;
        SafeCopy(&item, reinterpret_cast<void*>(list + 8 + 16 * i), 8);
        uint64_t iw[8] = {}, rw[6] = {};
        if (item) SafeCopy(iw, item, sizeof(iw));
        uint8_t* rec = reinterpret_cast<uint8_t*>(iw[6]);
        if (rec) SafeCopy(rw, rec, sizeof(rw));
        std::string text;
        for (uint64_t w : {iw[0], iw[1], iw[2], iw[3], iw[4], iw[5], iw[7], rw[0], rw[1], rw[3], rw[4], rw[5], pair[0]}) {
            char b[48] = {};
            if (w > 0x10000 && SafeCopy(b, reinterpret_cast<void*>(w), 40)) {
                int n = 0;
                while (n < 40 && b[n] >= 32 && b[n] < 127) ++n;
                if (n >= 4 && (b[n] == 0 || n == 40)) {
                    b[n] = 0;
                    text += std::string("'") + b + "' ";
                }
            }
        }
        int32_t value = 0;
        uint16_t flags = 0;
        if (rec) {
            SafeCopy(&value, rec + 0x14, 4);
            SafeCopy(&flags, rec + 0x1e, 2);
        }
        Log("QDUMP %u pairword %llx item %p: %llx %llx %llx %llx %llx %llx q %llx | rec %p: %llx %llx %llx value %d flags %x %s", i,
            static_cast<unsigned long long>(pair[0]), item, (unsigned long long)iw[0], (unsigned long long)iw[1], (unsigned long long)iw[2],
            (unsigned long long)iw[3], (unsigned long long)iw[4], (unsigned long long)iw[5], (unsigned long long)iw[7], rec,
            (unsigned long long)rw[0], (unsigned long long)rw[1], (unsigned long long)rw[2], value, flags, text.c_str());
    }
}
static void __fastcall HookFinalize(int64_t list, uint32_t count) {
    const uint64_t t = PerfNow();
    if (g_queryMode.load() == 1 && !g_queryNoSpin.load()) {
        // Same flush the game does first (0x1289c30 with the device wrapper at 0x6745b20 and 1), then no waiting.
        using FlushFn = bool(__fastcall*)(void*, char);
        reinterpret_cast<FlushFn>(g_base + 0x1289c30)(g_base + 0x6745b20, 1);
        void** const ctx = *reinterpret_cast<void***>(g_base + 0x6745b20);
        using GetDataFn = int(__fastcall*)(void*, void*, int64_t*, uint32_t, uint32_t);
        const GetDataFn getData = ctx ? reinterpret_cast<GetDataFn>((*reinterpret_cast<void***>(ctx))[0xe8 / 8]) : nullptr;
        const auto store = [](uint8_t* rec, int64_t v) {
            *reinterpret_cast<uint16_t*>(rec + 0x1e) |= 5;
            *reinterpret_cast<int32_t*>(rec + 0x14) = v < 0x7fffffff ? static_cast<int32_t>(v) : 0x7fffffff;
        };
        ++g_finalizeCall;
        if (getData) {
            // Older ones first.
            size_t keep = 0;
            for (size_t i = 0; i < g_pendingQueries.size(); ++i) {
                PendingQuery pq = g_pendingQueries[i];
                if ((pq.rec[0x1e] & 4) != 0) continue;  // the game has it already
                int64_t v = 0;
                const int r = getData(ctx, pq.query, &v, 8, 1);
                if (r == 0) {
                    store(pq.rec, v);
                    ++g_deferLate;
                } else if (r == 1 && g_finalizeCall - pq.call < 6) {
                    g_pendingQueries[keep++] = pq;
                } else {
                    ++g_deferDropped;
                }
            }
            g_pendingQueries.resize(keep);
            for (uint32_t i = 0; i < count && static_cast<int>(count) > 0; ++i) {
                uint8_t* const item = *reinterpret_cast<uint8_t**>(list + 8 + 16 * i);
                uint8_t* const rec = *reinterpret_cast<uint8_t**>(item + 0x30);
                void* const query = *reinterpret_cast<void**>(item + 0x38);
                if ((rec[0x1e] & 4) != 0 || !query) continue;
                int64_t v = 0;
                const int r = getData(ctx, query, &v, 8, 1);
                if (r == 0) store(rec, v);
                else if (r == 1) {
                    g_pendingQueries.push_back({rec, query, g_finalizeCall});
                    ++g_finalizeNotReady;
                }
            }
            g_deferPending = g_pendingQueries.size();
        }
    } else if (!g_queryNoSpin.load()) {
        g_origFinalize(list, count);
        if (g_queryDump.load() > 0 && g_queryDump.fetch_sub(1) > 0) DumpQueryItems(list, count);
    } else {
        void** const ctx = *reinterpret_cast<void***>(g_base + 0x6745b20);
        using GetDataFn = int(__fastcall*)(void*, void*, int64_t*, uint32_t, uint32_t);
        const GetDataFn getData = ctx ? reinterpret_cast<GetDataFn>((*reinterpret_cast<void***>(ctx))[0xe8 / 8]) : nullptr;
        for (uint32_t i = 0; getData && i < count && static_cast<int>(count) > 0; ++i) {
            uint8_t* const item = *reinterpret_cast<uint8_t**>(list + 8 + 16 * i);
            uint8_t* const rec = *reinterpret_cast<uint8_t**>(item + 0x30);
            void* const query = *reinterpret_cast<void**>(item + 0x38);
            if ((rec[0x1e] & 4) != 0 || !query) continue;
            int64_t v = 0;
            const int r = getData(ctx, query, &v, 8, 1);
            if (r == 0) {
                *reinterpret_cast<uint16_t*>(rec + 0x1e) |= 5;
                *reinterpret_cast<int32_t*>(rec + 0x14) = v < 0x7fffffff ? static_cast<int32_t>(v) : 0x7fffffff;
            } else {
                ++g_finalizeNotReady;
            }
        }
    }
    g_usFinalize += PerfNow() - t;
    ++g_finalizeCalls;
    g_finalizeItems += count;
}

// The occlusion step of a view's scene submit (0x1188fa0, called at 0x12bb8f4 with the view's +0x1bf0 object, the view, the
// pass mask). While the object's byte +0x187 is set it waits on its condition variable (+0x230, lock +0x232, 100 ms steps):
// last frame's occlusion data for this view is not done yet. Mask bit 1 clear makes it skip occlusion for the frame.
// Lab: time it per view; occlskip 1 skips occlusion for a view whose data is still busy instead of waiting.
using OcclFn = uint64_t(__fastcall*)(uint8_t*, uint8_t*, uint64_t, char);
static OcclFn g_origOccl;
static std::atomic<uint64_t> g_usOccl[3], g_occlCalls[3], g_occlBusy[3];
// Fable (2026-11-05, static): the wait is for +0x188, set by the render thread's OcclDepthBufferReadback pass of last
// frame. 0 game's wait, 1 skip it for the game's own view only, 2 skip it for every view. "busy" counts waits that would happen.
static std::atomic<int> g_occlSkip{0};
static uint64_t __fastcall HookOccl(uint8_t* occl, uint8_t* view, uint64_t mask, char flag) {
    const int k = view == g_eyeA.load() ? 0 : view == g_eyeB.load() ? 1 : 2;
    const bool busy = occl && *(occl + 0x187) != 0 && *(occl + 0x188) == 0;
    if (busy) ++g_occlBusy[k];
    const int mode = g_occlSkip.load();
    if (busy && (mode == 2 || (mode == 1 && k == 2))) mask &= ~1ull;
    const uint64_t t = PerfNow();
    const uint64_t r = g_origOccl(occl, view, mask, flag);
    g_usOccl[k] += PerfNow() - t;
    ++g_occlCalls[k];
    return r;
}

static void* __fastcall HookSceneSubmit(uint8_t* view, void* a, uint32_t mask, char b) {
    if (view == ActiveView()) {
        static uint8_t saved = 1;
        static bool resting = false;
        const bool want = g_restFlat && g_xrEyes;
        uint8_t* flag = view + 0x11d8;
        if (want && !resting) {
            saved = *flag;
            resting = true;
            Log("REST flat view, flag was %u", saved);
        }
        if (want) {
            *flag = 0;
        } else if (resting) {
            *flag = saved;
            resting = false;
            Log("REST flat view off");
        }
    }
    {
        if (g_labProbes) {
            std::lock_guard<std::mutex> l(g_statsLock);
            ++g_sceneSubmits[view];
            g_sceneMask[view] = mask;
        }
    }
    // Eyes read the main view's Adapted Lum, so they have the exposure the game chose. The handle is only lent while
    // the scene submit copies the view into its job: if it stayed, rebuilding an eye would free the main view's buffer.
    // The game's own view only feeds the HUD in VR: the eyes are the picture and the monitor shows an eye. It runs one
    // frame in this many, because the UI overlay is drawn in its work. 0 every frame. 1 never, and the HUD freezes.
    bool mainInVr = false, menuUpNow = false;
    if (view == ActiveView() && g_xrEyes.load()) {
        mainInVr = true;
        // A pause menu only draws if this view runs every frame. So does the vendor screen's menu. In VR a still game camera says
        // nothing about that: standing still and looking around is normal, so it is not a reason to run this view.
        const bool menuUp = *reinterpret_cast<int*>(g_base + kPausedFlag) != 0 || g_vendorNow.load();
        menuUpNow = menuUp;
        static bool menuWas = false;
        if (menuUp != menuWas) {
            menuWas = menuUp;
            Log("MENU %s, game's own view %s", menuUp ? "up" : "down", menuUp ? "whole" : "as set");
        }
        const int every = menuUp || g_mainEveryOverride.load() ? 0 : g_skipMain.load();
        static uint32_t count = 0;
        ++count;
        if (every == 1 || (every > 1 && count % static_cast<uint32_t>(every) != 0)) {
            ++g_mainSkipped;
            SeqNote('s');
            return nullptr;
        }
    }
    // Lab: the eyes' level of detail value (view +0x1d14, the game sets 0.675 for the eyes, 0.863 for its own view).
    if (const float lod = g_eyeLod.load(); lod > 0 && (view == g_eyeA.load() || view == g_eyeB.load())) *reinterpret_cast<float*>(view + g_eyeLodOff.load()) = lod;
    uint8_t* main = g_shareLum ? ActiveView() : nullptr;
    // Lab. 0: both eyes read the game's own view's exposure. 1: each eye keeps its own. 2: left keeps its own, right reads left's.
    const int lumFrom = g_lumFrom.load();
    if (main && lumFrom != 0 && (view == g_eyeA.load() || view == g_eyeB.load())) {
        const bool right = view == g_eyeB.load();
        uint8_t* const src = lumFrom == 2 && right ? g_eyeA.load() : nullptr;
        uint8_t saved[0x38];
        if (src) {
            memcpy(saved, view + 0x1740, sizeof(saved));
            memcpy(view + 0x1740, src + 0x1740, sizeof(saved));
        }
        const uint64_t t = PerfNow();
        void* r = g_origSceneSubmit(view, a, mask, b);
        g_usEyeSubmit += PerfNow() - t;
        if (src) memcpy(view + 0x1740, saved, sizeof(saved));
        return r;
    }
    if (main && view != main && (view == g_eyeA.load() || view == g_eyeB.load())) {
        uint8_t saved[0x38];
        memcpy(saved, view + 0x1740, sizeof(saved));
        memcpy(view + 0x1740, main + 0x1740, sizeof(saved));
        const uint64_t t = PerfNow();
        // Lab, Fable's leads. Defer: the game thread does not wait for this eye's model jobs, as with the main view.
        // Share: the right eye takes the left's lights and key light shadows, by the submit's own share struct.
        static void* leftResult = nullptr;
        const bool isLeft = view == g_eyeA.load();
        void* const share = g_eyeShare.load() && !isLeft && leftResult ? leftResult : a;
        void* r = g_origSceneSubmit(view, share, mask, g_eyeDefer.load() ? 1 : b);
        if (isLeft) leftResult = r;
        g_usEyeSubmit += PerfNow() - t;
        memcpy(view + 0x1740, saved, sizeof(saved));
        return r;
    }
    if (view == ActiveView()) {
        SeqNote('M');
        g_mainMaskSeen = mask;
        if (mainInVr && !menuUpNow && g_mainMask.load()) mask = g_mainMask.load();
    }
    const uint64_t t = PerfNow();
    void* r = g_origSceneSubmit(view, a, mask, b);
    g_usMainSubmit += PerfNow() - t;
    return r;
}

// Lab, 1.03: in play the game's own view only feeds the HUD (pass mask Light), yet it still finds and prepares everything its
// camera sees, about 2.3 ms a tick on RigB. With this on, its camera gets a pinhole lens there, so almost nothing is in view,
// while the HUD passes still run. Same condition as the Light mask: VR eyes on, no pause menu, no vendor screen.
static std::atomic<float> g_mainPinhole{0.f};  // half width of the lens as a tangent, 0 off
// 1.03: in play the game's own view only places the HUD, and in-world prompts (a vendor's button, say) are placed by its
// camera: with the game's 47 degree lens, things you can see in the headset are often outside it, so the game hides or
// clips their prompts. FlatCameraWiden (percent of the lens's width, 100 the game's) widens that camera's lens, so more of
// what the headset shows is inside it. Same condition as the Light mask: VR eyes on, no pause menu, no vendor screen.
static std::atomic<int> g_flatWiden{100};
// The game's own reticle, removed at its source (1.12). GUI2::ScreenUIElementReticle, vtable slot 21 (0x643590) sends the
// reticle's data to the HTML UI. Every time it runs while the element is visible (+0x18), the element's own Hide is called.
// Changing the data block instead (type, position, aiming byte) did not hide it.
static const uint8_t kReticleFlushBytes[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57};
using ReticleFlushFn = void(__fastcall*)(uint8_t*);
static ReticleFlushFn g_origReticleFlush;
static void __fastcall HookReticleFlush(uint8_t* self) {
    if (g_reticleMode.load() == 7 && self[0x18]) {
        // The element's own Hide (ScreenUIElement vtable slot 12, 0x170d4e0): clears its visible byte at +0x18 and tells the UI.
        using HideFn = void(__fastcall*)(uint8_t*);
        (*reinterpret_cast<HideFn**>(self))[12](self);
        static int hides = 0;
        if (++hides <= 5 || hides % 200 == 0) Log("RETICLE hidden, %d times", hides);
    }
    g_origReticleFlush(self);
}

// The game's own graphics settings the mod sets for VR (1.3.2, build 134): on a new install and from the Performance page's
// button. Each has its registry name (read once at start, saved at exit) and its place in the live settings block, both from
// the game's settings table at 0x16da900 (static, v3.630.1.0, RE_NOTES "Optimize sets every game setting"). Kind 1 is a byte,
// 4 a 32-bit number, 0 a float the registry keeps in thousandths (film grain and motion blur: 1 there is 0.001 in the block).
// Must be off in VR: ray tracing (its denoiser history is shared, so the eye drawn second flickers, player report 2026-12-03),
// the game's frame generation, and the screen-space effects. Demanding ones low, the rest about Medium (Steve, 2026-12-03).
static const wchar_t kGameGraphicsKey[] = L"Software\\Insomniac Games\\Ratchet & Clank - Rift Apart\\Graphics";
// live 0: changed only at the next start. Switching ray tracing and frame generation off in the running game removed the D3D12
// device 2 s later in 3D (RigB, build 134, page fault at 0); textures, filtering and shadows rebuild resources too, so the same.
struct VrGameSetting { const wchar_t* name; DWORD value; size_t offset; int kind; bool live; };
static const VrGameSetting kVrGameSettings[] = {
    {L"RTReflections", 0, 0xa8, 4, false}, {L"RTShadows", 0, 0xb4, 4, false}, {L"RTAmbientOcclusion", 0, 0xb8, 4, false},
    {L"FrameGen", 0, 0x144, 4, false}, {L"DLSSG", 0, 0x140, 1, false},
    {L"AmbientOcclusionQuality", 0, 0x5c, 4, true}, {L"ScreenSpaceReflections", 0, 0x84, 4, true}, {L"DOFQuality", 0, 0x58, 4, true},
    {L"FilmGrainStrength", 1, 0x64, 0, true}, {L"MotionBlurScale", 1, 0x60, 0, true},
    {L"Bloom", 0, 0x6c, 1, true}, {L"Vignette", 0, 0x6d, 1, true}, {L"ChromaticAberration", 0, 0x6e, 1, true},
    {L"LensFlares", 0, 0x81, 1, true}, {L"ScreenEffects", 0, 0x82, 1, true}, {L"ScreenShake", 0, 0x148, 1, true},
    {L"TextureQuality", 1, 0x4c, 4, false},    // Medium
    {L"TextureFiltering", 2, 0x50, 4, false},  // Anisotropic 4x
    {L"ShadowQuality", 1, 0x54, 4, false},     // Low
    {L"LevelOfDetail", 1, 0x70, 4, true},     // Low
    {L"VehicleDetail", 0, 0x74, 4, true},     // traffic, Low
    {L"HairQuality", 1, 0x7c, 4, true},       // Low
    {L"ParticleLighting", 0, 0x9c, 4, true},  // Low
};
// The game's live graphics settings (static, v3.630.1.0; RE_NOTES "1.13"). The platform object is at *[0x684bda0]; its vtable slot
// 0x130/8 returns the current settings block (0x150 bytes) and the slot holding 0x1683a50 takes a new block, as the game's own
// menu does when it commits: it validates, stores, saves and tells the game. Run on the game thread, from the camera hook.
static const size_t kPlatformHolder = 0x684bda0, kPlatformSet = 0x1683a50, kPlatformGetSlot = 0x130 / 8;
static const uint8_t kPlatformGetterBytes[] = {0x48, 0x8b, 0x05, 0xf9, 0x9e, 0x1c, 0x05, 0x48, 0x8b, 0x00, 0xc3};
static const uint8_t kPlatformSetBytes[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x7c, 0x24, 0x10, 0x55, 0x48, 0x8d, 0xac, 0x24, 0xf0, 0xfc, 0xff, 0xff, 0x48, 0x81, 0xec, 0x10, 0x04, 0x00, 0x00};
static std::atomic<int> g_gsWanted{0};  // 1 log the block, 2 apply the VR values now
static std::atomic<bool> g_gsLiveOk{false};
static std::atomic<ULONGLONG> g_gsAppliedAt{0};
static std::atomic<bool> g_gsRestart{false};  // some settings wait for the next start
static void GameSettingsLive(int what) {
    void** holder = *reinterpret_cast<void***>(g_base + kPlatformHolder);
    void** plat = holder ? static_cast<void**>(*holder) : nullptr;
    if (!plat) {
        Log("GSLIVE no platform object yet");
        return;
    }
    void** vt = *reinterpret_cast<void***>(plat);
    int setSlot = -1;
    for (int i = 0; i < 0x80; ++i)
        if (vt[i] == g_base + kPlatformSet) setSlot = i;
    using GetFn = const uint8_t*(__fastcall*)(void*);
    using SetFn = void(__fastcall*)(void*, const void*);
    const uint8_t* cur = reinterpret_cast<GetFn>(vt[kPlatformGetSlot])(plat);
    const auto i32 = [](const uint8_t* b, size_t o) { return *reinterpret_cast<const int*>(b + o); };
    const auto f32 = [](const uint8_t* b, size_t o) { return *reinterpret_cast<const float*>(b + o); };
    const auto show = [&](const char* when, const uint8_t* b) {
        Log("GSLIVE %s: dof %d ao %d blur %.4f grain %.4f bloom %u vignette %u chromatic %u lod %d traffic %d hair %d ssr %d particle %d", when, i32(b, 0x58), i32(b, 0x5c), f32(b, 0x60), f32(b, 0x64),
            b[0x6c], b[0x6d], b[0x6e], i32(b, 0x70), i32(b, 0x74), i32(b, 0x7c), i32(b, 0x84), i32(b, 0x9c));
        Log("GSLIVE %s: rt reflections %d shadows %d ao %d | frame gen %d dlssg %u | textures %d filtering %d shadows %d | lens flares %u screen effects %u shake %u", when, i32(b, 0xa8), i32(b, 0xb4), i32(b, 0xb8),
            i32(b, 0x144), b[0x140], i32(b, 0x4c), i32(b, 0x50), i32(b, 0x54), b[0x81], b[0x82], b[0x148]);
    };
    Log("GSLIVE platform %p set slot %d", plat, setSlot);
    show("now", cur);
    if (what != 2) return;
    if (setSlot < 0) {
        Log("GSLIVE the game's set function is not in the table, nothing changed");
        return;
    }
    alignas(16) uint8_t block[0x150];
    memcpy(block, cur, sizeof(block));
    int later = 0;
    for (const VrGameSetting& g : kVrGameSettings) {
        const bool same = g.kind == 1 ? block[g.offset] == g.value : g.kind == 4 ? *reinterpret_cast<const int*>(block + g.offset) == static_cast<int>(g.value) : true;
        if (!g.live) {
            if (!same) {
                Log("GSLIVE %ls left for the next start", g.name);
                ++later;
            }
            continue;
        }
        if (g.kind == 1) block[g.offset] = static_cast<uint8_t>(g.value);
        else if (g.kind == 4) *reinterpret_cast<int*>(block + g.offset) = static_cast<int>(g.value);
        else *reinterpret_cast<float*>(block + g.offset) = g.value / 1000.0f;
    }
    reinterpret_cast<SetFn>(vt[setSlot])(plat, block);
    show("after", reinterpret_cast<GetFn>(vt[kPlatformGetSlot])(plat));
    g_gsAppliedAt = GetTickCount64();
    // The rest is written to the registry before the game reads it at the next start (ApplyVrGameSettings), as the game saves
    // its own values over the registry when it exits.
    if (later) WritePrivateProfileStringW(L"VR", L"OptimizeGameSettings", L"1", (g_dir + L"RiftApartVR.ini").c_str());
    g_gsRestart = later > 0;
    Log("GSLIVE applied, %d left for the next start", later);
}

static void __fastcall HookCameraSubmit(uint8_t* view, const uint8_t* desc) {
    if (g_gsWanted.load() != 0 && view == ActiveView()) {
        const int what = g_gsWanted.exchange(0);
        if (what) GameSettingsLive(what);
    }
    if (g_labProbes) {
        std::lock_guard<std::mutex> l(g_statsLock);
        ++g_cameraSubmits[{static_cast<size_t>(reinterpret_cast<uint8_t*>(_ReturnAddress()) - g_base), view}];
    }
    const bool isMain = view == ActiveView();
    if (isMain) {
        memcpy(g_mainLensGame, desc + 0x1c0, sizeof(g_mainLensGame));
        g_mainLensValid = true;
        // Which code is driving the game's camera (1.2.4): the game addresses on the way here, logged when they change and have
        // held for half a second, with what the mod made of it. Matched to camera types offline (RE_NOTES "Camera paths").
        void* frames[8] = {};
        const USHORT n = RtlCaptureStackBackTrace(1, 8, frames, nullptr);
        uint32_t path[8] = {};
        int m = 0;
        for (USHORT i = 0; i < n && m < 5; ++i) {
            const uint8_t* a = static_cast<uint8_t*>(frames[i]);
            if (a >= g_base && a < g_base + g_textStart + g_textSize) path[m++] = static_cast<uint32_t>(a - g_base);
        }
        // The game's own view is submitted from more than one place per frame, so the paths seen over each second are compared
        // as a set; a change that holds for two seconds is logged.
        char key[64];
        snprintf(key, sizeof(key), "%x/%x/%x", path[1], path[2], path[3]);
        static std::set<std::string> window, last, shown;
        static ULONGLONG windowStart = 0;
        static int lines = 0, same = 0;
        window.insert(key);
        const ULONGLONG nowMs = GetTickCount64();
        if (!windowStart) windowStart = nowMs;
        if (nowMs - windowStart >= 1000) {
            windowStart = nowMs;
            same = window == last ? same + 1 : 0;
            last = window;
            window.clear();
            if (same >= 1 && last != shown && lines < 300) {
                shown = last;
                ++lines;
                std::string all;
                for (const std::string& k : shown) all += (all.empty() ? "" : " ") + k;
                const float p5 = *reinterpret_cast<const float*>(desc + 0x1c0 + 20);
                const double vfov = p5 != 0 ? 2.0 * atan(1.0 / fabs(p5)) * 57.29577951 : 0;
                Log("CAMERA paths %s | lens %.2f, %s%s, paused %d", all.c_str(), vfov, g_xrEyes.load() ? "3D world" : "flat screen",
                    g_vendorNow.load() ? ", vendor screen" : "", *reinterpret_cast<int*>(g_base + kPausedFlag));
            }
        }
    }
    const float pin = g_mainPinhole.load();
    const int widen = g_flatWiden.load();
    if ((pin > 0 || widen != 100) && isMain && g_xrEyes.load() && g_mainMask.load() && *reinterpret_cast<int*>(g_base + kPausedFlag) == 0 && !g_vendorNow.load()) {
        // The description is laid out as a view: pose at +0, lens without jitter at +0x1c0, near and far at +0x3f8 and +0x3fc.
        alignas(16) static uint8_t newDesc[0x600];
        memcpy(newDesc, desc, sizeof(newDesc));
        float pose[16];
        memcpy(pose, desc, sizeof(pose));
        const float* lens = reinterpret_cast<const float*>(desc + 0x1c0);
        const float nearZ = *reinterpret_cast<const float*>(desc + 0x3f8), farZ = *reinterpret_cast<const float*>(desc + 0x3fc);
        float tx = pin, ty = pin;
        if (pin <= 0 && lens[0] != 0 && lens[5] != 0) {
            tx = 1.0f / fabsf(lens[0]) * widen / 100.0f;
            ty = 1.0f / fabsf(lens[5]) * widen / 100.0f;
        }
        if (tx > 0 && ty > 0) {
            reinterpret_cast<LensPerspFn>(g_base + kLensPersp.rva)(newDesc, nearZ, farZ, -tx, tx, -ty, ty, 0, 0, 0, 0, 0, 0);
            reinterpret_cast<LensPoseFn>(g_base + kLensPose.rva)(newDesc, pose);
            static int said = 0;
            if (said++ == 0) Log("MAIN lens widened to tan %.3f x %.3f (widen %d, pinhole %.4f), near %.3f far %.1f", tx, ty, widen, pin, nearZ, farZ);
            g_origCameraSubmit(view, newDesc);
            return;
        }
    }
    g_origCameraSubmit(view, desc);
}

static void InstallHooks() {
    if (!Check(kOffscreenRenderAll) || !Check(kCameraSubmit) || !Check(kOffscreenCreate) || !Check(kSceneSubmit) || !Check(kViewCreate) || !Check(kLensPersp) || !Check(kLensPose) || !Check(kJitter) || !Check(kBufferSize) || !Check(kTone) || !Check(kCameraPush)) return;
    MH_Initialize();
    MH_CreateHook(g_base + kOffscreenRenderAll.rva, reinterpret_cast<void*>(&HookRenderAll), reinterpret_cast<void**>(&g_origRenderAll));
    MH_CreateHook(g_base + kSceneSubmit.rva, reinterpret_cast<void*>(&HookSceneSubmit), reinterpret_cast<void**>(&g_origSceneSubmit));
    if (Check(kOcclUpdate)) {
        Log("OCCL hook %s", MH_StatusToString(MH_CreateHook(g_base + kOcclUpdate.rva, reinterpret_cast<void*>(&HookOccl), reinterpret_cast<void**>(&g_origOccl))));
        MH_EnableHook(g_base + kOcclUpdate.rva);
    }
    if (Check(kFinalizeQueries)) {
        Log("QUERIES hook %s", MH_StatusToString(MH_CreateHook(g_base + kFinalizeQueries.rva, reinterpret_cast<void*>(&HookFinalize), reinterpret_cast<void**>(&g_origFinalize))));
        MH_EnableHook(g_base + kFinalizeQueries.rva);
    }
    MH_CreateHook(g_base + kCameraSubmit.rva, reinterpret_cast<void*>(&HookCameraSubmit), reinterpret_cast<void**>(&g_origCameraSubmit));
    if (memcmp(g_base + 0x643590, kReticleFlushBytes, sizeof(kReticleFlushBytes)) == 0) {
        const MH_STATUS s = MH_CreateHook(g_base + 0x643590, reinterpret_cast<void*>(&HookReticleFlush), reinterpret_cast<void**>(&g_origReticleFlush));
        Log("RETICLE hook %s", MH_StatusToString(s));
        g_gsLiveOk = memcmp(g_base + 0x1681ea0, kPlatformGetterBytes, sizeof(kPlatformGetterBytes)) == 0 && memcmp(g_base + kPlatformSet, kPlatformSetBytes, sizeof(kPlatformSetBytes)) == 0;
        Log("GSLIVE code %s", g_gsLiveOk.load() ? "as expected" : "not as expected, the Optimize row waits for the next launch");
        g_reticleHooked = s == MH_OK;
    } else {
        Log("RETICLE code not as expected, left alone");
    }
    MH_CreateHook(g_base + kViewCreate.rva, reinterpret_cast<void*>(&HookViewCreate), reinterpret_cast<void**>(&g_origViewCreate));
    MH_CreateHook(g_base + kCameraPush.rva, reinterpret_cast<void*>(&HookCameraPush), reinterpret_cast<void**>(&g_origCameraPush));
    MH_CreateHook(g_base + kTone.rva, reinterpret_cast<void*>(&HookTone), reinterpret_cast<void**>(&g_origTone));
    MH_CreateHook(g_base + 0x11212d0, reinterpret_cast<void*>(&HookModelQueue), reinterpret_cast<void**>(&g_origModelQueue));
    Log("VFXQ hook %s", MH_StatusToString(MH_CreateHook(g_base + 0x139dc80, reinterpret_cast<void*>(&HookVfxQueue), reinterpret_cast<void**>(&g_origVfxQueue))));
    // Lab only: it runs for every pass of every view, every frame (removed in build 68 for that cost).
    if (GetPrivateProfileIntW(L"VR", L"LabProbes", 0, (g_dir + L"RiftApartVR.ini").c_str()) != 0)
        Log("PASSQ hook %s", MH_StatusToString(MH_CreateHook(g_base + 0x1215870, reinterpret_cast<void*>(&HookPassQueue), reinterpret_cast<void**>(&g_origPassQueue))));
    MH_CreateHook(g_base + kBufferSize.rva, reinterpret_cast<void*>(&HookBufferSize), reinterpret_cast<void**>(&g_origBufferSize));
    const MH_STATUS st = MH_EnableHook(MH_ALL_HOOKS);
    Log("HOOKS %s", MH_StatusToString(st));
}

static void LogManager() {
    uint8_t m[0x110];
    if (!SafeCopy(m, g_base + kManager, sizeof(m))) return;
    const uint8_t* pool = *reinterpret_cast<uint8_t**>(m);
    const uint64_t used = *reinterpret_cast<uint64_t*>(m + 8);
    Log("MANAGER pool %p used mask %llx count %d capacity %d active %p second %p frames %llu", pool, used, *reinterpret_cast<int*>(m + 0x10), *reinterpret_cast<int*>(m + 0x14), *reinterpret_cast<void**>(m + 0xf8), *reinterpret_cast<void**>(m + 0x100), g_frames.load());
    for (int i = 0; i < 8; ++i) {
        uint8_t* s = reinterpret_cast<uint8_t**>(m + 0x30)[i];
        if (!s) continue;
        char name[48] = "?";
        const char* np = nullptr;
        if (SafeCopy(&np, s + 0x16c88, 8) && np) SafeCopy(name, np, sizeof(name) - 1);
        name[sizeof(name) - 1] = 0;
        Log("SLOT %d %p '%s' %dx%d kind %d flags %x mask %x format %d texture %p buffers %p", i, s, name, *reinterpret_cast<int*>(s + 0x16c70), *reinterpret_cast<int*>(s + 0x16c74), *reinterpret_cast<int*>(s + 0x16c7c), *reinterpret_cast<uint32_t*>(s + 0x16ccc), *reinterpret_cast<uint32_t*>(s + 0x16cd4), *reinterpret_cast<uint32_t*>(s + 0x16cd0), *reinterpret_cast<void**>(s + 0x2088), *reinterpret_cast<void**>(s + 0x2098));
    }
    Log("SHOW slot value %d", *reinterpret_cast<int*>(g_base + kShowSlot));
}

static void LogStats() {
    std::lock_guard<std::mutex> l(g_statsLock);
    for (auto& e : g_cameraSubmits) Log("CAMERA submit from rva %zx to view %p: %llu", e.first.first, e.first.second, e.second);
    for (auto& e : g_sceneSubmits) Log("SCENE submit view %p: %llu mask %x", e.first, e.second, g_sceneMask[e.first]);
    Log("FRAMES %llu", g_frames.load());
    g_cameraSubmits.clear();
    g_sceneSubmits.clear();
}

// The engine's texture wraps the resource: view +0x2088 texture, +0x40 wrapper, +0x38 record, +0 the ID3D12Resource,
// record +0x28 the state the engine tracks. Only trusted if its vtable is in D3D12Core.dll.
static uint8_t* EyeRecord(uint8_t* eye) {
    uint8_t* tex = *reinterpret_cast<uint8_t**>(eye + 0x2088);
    uint8_t* wrap = tex ? *reinterpret_cast<uint8_t**>(tex + 0x40) : nullptr;
    return wrap ? *reinterpret_cast<uint8_t**>(wrap + 0x38) : nullptr;
}

static void* EyeTexture(uint8_t* eye) {
    uint8_t* rec = EyeRecord(eye);
    void* res = nullptr;
    if (!rec || !SafeCopy(&res, rec, 8) || !res) return nullptr;
    void* vt = nullptr;
    HMODULE core = GetModuleHandleW(L"D3D12Core.dll");
    HMODULE owner = nullptr;
    if (!core || !SafeCopy(&vt, res, 8) || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(vt), &owner) || owner != core) {
        Log("EYE resource not in D3D12Core: %p vtable %p", res, vt);
        return nullptr;
    }
    return res;
}

static void DumpEyes(const std::string& name) {
    std::lock_guard<std::mutex> l(g_eyesLock);
    CreateDirectoryW((g_dir + L"vrlab_shots").c_str(), nullptr);
    std::vector<void*> res;
    std::vector<uint32_t> states;
    std::vector<std::wstring> paths;
    int i = 0;
    for (uint8_t* eye : g_eyes) {
        void* r = EyeTexture(eye);
        if (!r) continue;
        res.push_back(r);
        states.push_back(*reinterpret_cast<uint32_t*>(EyeRecord(eye) + 0x28));
        paths.push_back(g_dir + L"vrlab_shots\\" + std::wstring(name.begin(), name.end()) + (i == 0 ? L"_L.bmp" : i == 1 ? L"_R.bmp" : L"_X.bmp"));
        ++i;
    }
    std::vector<const wchar_t*> ptrs;
    for (auto& p : paths) ptrs.push_back(p.c_str());
    const bool ok = !res.empty() && CaptureRequest(res.data(), states.data(), ptrs.data(), static_cast<int>(res.size()));
    Log("DUMP queued %d images: %s", static_cast<int>(res.size()), ok ? "yes" : "no");
}

// Reads only: lists pointers in an engine texture object and which module each one's first word (a vtable) lies in.
static void WalkObject(const char* label, const uint8_t* obj, size_t size) {
    Log("WALK %s %p", label, obj);
    for (size_t off = 0; off < size; off += 8) {
        void* v = nullptr;
        if (!SafeCopy(&v, obj + off, 8) || reinterpret_cast<uint64_t>(v) < 0x10000) continue;
        void* vt = nullptr;
        if (!SafeCopy(&vt, v, 8)) continue;
        HMODULE own = nullptr, of = nullptr;
        wchar_t a[64] = L"-", b[64] = L"-";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(v), &own)) {
            wchar_t full[MAX_PATH];
            GetModuleFileNameW(own, full, MAX_PATH);
            wcsncpy(a, wcsrchr(full, L'\\') + 1, 63);
        }
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(vt), &of)) {
            wchar_t full[MAX_PATH];
            GetModuleFileNameW(of, full, MAX_PATH);
            wcsncpy(b, wcsrchr(full, L'\\') + 1, 63);
        }
        Log("  +%#05zx %p in %ls first word %p in %ls", off, v, a, vt, b);
    }
}

static void TexInfo() {
    std::lock_guard<std::mutex> l(g_eyesLock);
    if (g_eyes.empty()) return;
    uint8_t* tex = *reinterpret_cast<uint8_t**>(g_eyes[0] + 0x2088);
    WalkObject("texture", tex, 0x100);
    uint8_t* inner = *reinterpret_cast<uint8_t**>(tex + 0x40);
    WalkObject("inner", inner, 0x200);
}

// ---- mod menu by keyboard (1.2.1): Insert (MenuKey in the ini) opens and closes it, Steve's choice 2026-11-10 (an exception to
// the lab's "no Insert alone" rule). Insert is free in the game's default bindings and in the bundled OFXR layer (F6 with
// Ctrl+Alt, F8, F9, F10, F11). While the menu is open, and until the keys that closed it are let
// go, key presses do not reach the game: raw input key-downs are blanked and key messages dropped. Key-ups always pass, so a key
// held when the menu opened is never stuck. ----
static std::atomic<bool> g_menuOpen{false};
static std::atomic<bool> g_keysSwallow{false};
static std::atomic<bool> g_menuKeys{false};  // the last menu input came from the keyboard: the help line shows keys
static std::atomic<int> g_menuKey{VK_INSERT};
static bool KeysBlocked() { return g_menuOpen.load() || g_keysSwallow.load(); }
using GetRawInputDataFn = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
static GetRawInputDataFn g_origRawData;
static std::atomic<uint32_t> g_keysBlocked{0};
// Keyboard events the game itself received (raw input and key messages), logged with the focus stats (1.3.2 build 135, focus tests).
static std::atomic<uint64_t> g_gameKeysRaw{0}, g_gameKeysMsg{0};
// 1.3.1: a key whose press the game never saw also loses its release. The game pauses on Esc's release, so closing the menu with Esc
// paused the game (RigB 2026-11-14). Keys held before the menu opened keep their release, so none sticks.
// Raw input and window messages are marked apart, so each path clears its own mark at the release.
static std::atomic<uint64_t> g_downBlocked[4], g_rawDownBlocked[4];
static bool TakeDownBlocked(std::atomic<uint64_t>* set, UINT vk) {
    if (vk >= 256) return false;
    return (set[vk / 64].fetch_and(~(1ull << (vk % 64))) >> (vk % 64)) & 1;
}
static void MarkDownBlocked(std::atomic<uint64_t>* set, UINT vk) {
    if (vk < 256) set[vk / 64].fetch_or(1ull << (vk % 64));
}
// 1.3.3: keys and mouse buttons the game saw go down and not yet up (raw input and window messages together). With VR on, the
// focus fix hides a focus loss from the game, so a key held when something else takes the front (the Start menu after a Windows
// key press, from a player's logs 2026-12-07) has its release go to that window: the game keeps the key held and Ratchet keeps
// running. When the game is back in front, ReleaseStuckKeys sends a release for every key the game still holds that is not
// physically held any more. Key-downs are never sent.
static std::atomic<uint64_t> g_gameDown[4];
static std::atomic<uint16_t> g_gameScan[256];  // make code, 0x100 for an E0 (extended) key
static std::atomic<uint32_t> g_gameMouseDown{0};  // bit 0 left, 1 right, 2 middle, 3 X1, 4 X2
static void SetGameDown(UINT vk, bool down, UINT scan) {
    if (vk == 0 || vk >= 255) return;
    if (down) {
        g_gameDown[vk / 64].fetch_or(1ull << (vk % 64));
        if (scan) g_gameScan[vk] = static_cast<uint16_t>(scan);
    } else {
        g_gameDown[vk / 64].fetch_and(~(1ull << (vk % 64)));
    }
}
static void SetMouseFromRaw(USHORT f) {
    static const USHORT downs[5] = {RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_5_DOWN};
    static const USHORT ups[5] = {RI_MOUSE_LEFT_BUTTON_UP, RI_MOUSE_RIGHT_BUTTON_UP, RI_MOUSE_MIDDLE_BUTTON_UP, RI_MOUSE_BUTTON_4_UP, RI_MOUSE_BUTTON_5_UP};
    for (int i = 0; i < 5; ++i) {
        if (f & downs[i]) g_gameMouseDown.fetch_or(1u << i);
        if (f & ups[i]) g_gameMouseDown.fetch_and(~(1u << i));
    }
}
static UINT WINAPI HookRawData(HRAWINPUT h, UINT cmd, LPVOID data, PUINT size, UINT headerSize) {
    const UINT r = g_origRawData(h, cmd, data, size, headerSize);
    if (data && cmd == RID_INPUT && r != static_cast<UINT>(-1) && r >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE) &&
        static_cast<RAWINPUT*>(data)->header.dwType == RIM_TYPEMOUSE) {
        SetMouseFromRaw(static_cast<RAWINPUT*>(data)->data.mouse.usButtonFlags);
    }
    if (data && cmd == RID_INPUT && r != static_cast<UINT>(-1) && r >= sizeof(RAWINPUTHEADER) + sizeof(RAWKEYBOARD)) {
        RAWINPUT* ri = static_cast<RAWINPUT*>(data);
        if (ri->header.dwType == RIM_TYPEKEYBOARD) {
            const UINT vk = ri->data.keyboard.VKey;
            const bool up = (ri->data.keyboard.Flags & RI_KEY_BREAK) != 0;
            bool blank = false;
            if (!up && KeysBlocked()) {
                MarkDownBlocked(g_rawDownBlocked, vk);
                blank = true;
            } else if (up && TakeDownBlocked(g_rawDownBlocked, vk)) {
                blank = true;
            }
            if (blank) {
                ri->data.keyboard.MakeCode = 0;
                ri->data.keyboard.VKey = 0xFF;
                ++g_keysBlocked;
            } else {
                ++g_gameKeysRaw;
                SetGameDown(vk, !up, ri->data.keyboard.MakeCode | ((ri->data.keyboard.Flags & RI_KEY_E0) ? 0x100u : 0u));
            }
        }
    }
    return r;
}

// ---- keep the game running without Windows focus, only while VR is on ----
static std::atomic<HWND> g_gameWindow{nullptr};
static std::atomic<bool> g_keepFocus{false};
static WNDPROC g_origWndProc;
static std::atomic<uint64_t> g_focusDropped{0};
// 1.3.2 build 135: Lock focus and Lock mouse (Options tab, LockFocus and LockMouse in the ini, both Off by default).
// From a keyboard and mouse player (1.3.1): after 5 to 10 minutes keys went dead and the character kept running. The focus fix
// here makes the game believe it is always in front, and the game runs in a window, so a click on another window (or a pop-up)
// took Windows focus without the game noticing: keys went to the other window and held keys never released in the game.
// Lock focus keeps other programs from taking the foreground (LockSetForegroundWindow); Lock mouse keeps the pointer inside the
// game window (ClipCursor) while the game is really in front. Both act only while VR is on; Alt+Tab and the Windows key still work.
static std::atomic<bool> g_lockFocus{false}, g_lockMouse{false};
static DWORD g_padThreadId = 0;
static std::atomic<bool> g_focusRelock{false}, g_clipDirty{false}, g_clipOn{false}, g_clipReleasedByWindow{false};
static std::atomic<uint64_t> g_lockCalls{0}, g_lockFails{0}, g_lockHeld{0}, g_unlockCalls{0}, g_clipCalls{0}, g_clipFails{0}, g_unclipCalls{0};
static RECT g_clipBefore{};  // the clip in place before Lock mouse first clipped (the game clips to its window in play), put back when the setting goes Off
// 1.3.4 build 137: a player's 1.3.3 log showed every focus loss starting at the Windows taskbar (Shell_TrayWnd). The game window
// reached under the taskbar, so the window-sized clip still let the pointer sit on the taskbar, and a right click (aim) opened the
// taskbar menu. Now, while the game clips the pointer itself (play), Lock mouse holds it in a small box at the window's middle; while
// the game does not (its menus) it holds it in the window minus the taskbar (the monitor's work area). The game's own ClipCursor calls
// are swapped for the mod's rectangle while Lock mouse holds the pointer, so the game cannot widen it again.
static constexpr LONG kClipBox = 64;
using ClipCursorFn = BOOL(WINAPI*)(const RECT*);
static ClipCursorFn g_origClipCursor;
static std::atomic<bool> g_gameClips{false}, g_lockBoxOn{false};
static RECT g_gameClipRect{}, g_lockRect{};
static std::atomic<uint64_t> g_gameClipCalls{0}, g_gameClipSwapped{0};
static BOOL RealClip(const RECT* r) { return g_origClipCursor ? g_origClipCursor(r) : ClipCursor(r); }
static BOOL WINAPI HookClipCursor(const RECT* r) {
    if (GetCurrentThreadId() != g_padThreadId) {  // the game's own call
        ++g_gameClipCalls;
        if (r) g_gameClipRect = *r;
        const bool had = g_gameClips.exchange(r != nullptr);
        if (had != (r != nullptr)) g_clipDirty = true;
        if (g_clipOn.load()) {
            ++g_gameClipSwapped;
            const RECT k = g_lockRect;
            return RealClip(&k);
        }
    }
    return RealClip(r);
}
using GetWindowFn = HWND(WINAPI*)();
static GetWindowFn g_origGetForeground, g_origGetActive, g_origGetFocus;
static HWND WINAPI HookGetForeground() {
    HWND g = g_gameWindow;
    return g_keepFocus && g ? g : g_origGetForeground();
}
static HWND WINAPI HookGetActive() {
    HWND g = g_gameWindow;
    return g_keepFocus && g ? g : g_origGetActive();
}
static HWND WINAPI HookGetFocus() {
    HWND g = g_gameWindow;
    return g_keepFocus && g ? g : g_origGetFocus();
}
static LRESULT CALLBACK FocusWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (KeysBlocked() && (m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_CHAR || m == WM_SYSCHAR)) {
        if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) MarkDownBlocked(g_downBlocked, static_cast<UINT>(w));
        return 0;
    }
    if ((m == WM_KEYUP || m == WM_SYSKEYUP) && TakeDownBlocked(g_downBlocked, static_cast<UINT>(w))) return 0;
    if (m == WM_KEYDOWN || m == WM_KEYUP || m == WM_SYSKEYDOWN || m == WM_SYSKEYUP) {
        ++g_gameKeysMsg;
        SetGameDown(static_cast<UINT>(w), m == WM_KEYDOWN || m == WM_SYSKEYDOWN, ((static_cast<UINT>(l) >> 16) & 0xff) | ((l & (1 << 24)) ? 0x100u : 0u));
    }
    switch (m) {
    case WM_LBUTTONDOWN: g_gameMouseDown.fetch_or(1u); break;
    case WM_LBUTTONUP: g_gameMouseDown.fetch_and(~1u); break;
    case WM_RBUTTONDOWN: g_gameMouseDown.fetch_or(2u); break;
    case WM_RBUTTONUP: g_gameMouseDown.fetch_and(~2u); break;
    case WM_MBUTTONDOWN: g_gameMouseDown.fetch_or(4u); break;
    case WM_MBUTTONUP: g_gameMouseDown.fetch_and(~4u); break;
    case WM_XBUTTONDOWN: g_gameMouseDown.fetch_or(HIWORD(w) == XBUTTON1 ? 8u : 16u); break;
    case WM_XBUTTONUP: g_gameMouseDown.fetch_and(HIWORD(w) == XBUTTON1 ? ~8u : ~16u); break;
    default: break;
    }
    if (m == WM_ACTIVATEAPP) {
        if (w) {
            g_focusRelock = true;  // Windows drops the foreground lock on Alt or a click: lock again as soon as the game is back
            g_clipDirty = true;
        } else if (g_clipOn.exchange(false)) {
            RealClip(nullptr);  // let the pointer go at once when the game leaves the front (Alt+Tab, Windows key)
            ++g_unclipCalls;
            g_clipReleasedByWindow = true;
        }
    }
    if (m == WM_MOVE || m == WM_SIZE || m == WM_WINDOWPOSCHANGED) g_clipDirty = true;
    if (g_keepFocus) {
        const bool losing = (m == WM_ACTIVATEAPP && w == FALSE) || (m == WM_ACTIVATE && LOWORD(w) == WA_INACTIVE) || m == WM_KILLFOCUS || (m == WM_NCACTIVATE && w == FALSE);
        if (losing) {
            ++g_focusDropped;
            return m == WM_NCACTIVATE ? TRUE : 0;
        }
    }
    return CallWindowProcW(g_origWndProc, h, m, w, l);
}
static BOOL CALLBACK FindGameWindow(HWND h, LPARAM) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    if (pid == GetCurrentProcessId() && IsWindowVisible(h) && wcscmp(cls, L"GameNxApp") == 0) {
        g_gameWindow = h;
        return FALSE;
    }
    return TRUE;
}
static void InstallFocusFix() {
    EnumWindows(FindGameWindow, 0);
    HWND g = g_gameWindow;
    if (!g) {
        Log("FOCUS game window not found");
        return;
    }
    HMODULE u = GetModuleHandleW(L"user32.dll");
    MH_CreateHook(GetProcAddress(u, "GetForegroundWindow"), reinterpret_cast<void*>(&HookGetForeground), reinterpret_cast<void**>(&g_origGetForeground));
    MH_CreateHook(GetProcAddress(u, "GetActiveWindow"), reinterpret_cast<void*>(&HookGetActive), reinterpret_cast<void**>(&g_origGetActive));
    MH_CreateHook(GetProcAddress(u, "GetFocus"), reinterpret_cast<void*>(&HookGetFocus), reinterpret_cast<void**>(&g_origGetFocus));
    MH_EnableHook(GetProcAddress(u, "GetForegroundWindow"));
    MH_EnableHook(GetProcAddress(u, "GetActiveWindow"));
    MH_EnableHook(GetProcAddress(u, "GetFocus"));
    {
        void* cc = reinterpret_cast<void*>(GetProcAddress(u, "ClipCursor"));
        const MH_STATUS a = MH_CreateHook(cc, reinterpret_cast<void*>(&HookClipCursor), reinterpret_cast<void**>(&g_origClipCursor));
        const MH_STATUS b = a == MH_OK ? MH_EnableHook(cc) : a;
        Log("MOUSE clip hook %s", MH_StatusToString(b));
    }
    g_origWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&FocusWndProc)));
    g_keepFocus = true;
    Log("FOCUS fix on, window %p", g);
}

// Always on, read only (1.3.2 build 135): whenever the real foreground window leaves the game (and when it comes back) log which
// program and window took it. Uses the original GetForegroundWindow, not the hooked one the game sees.
static HWND RealForeground() { return g_origGetForeground ? g_origGetForeground() : GetForegroundWindow(); }
static void DescribeWindow(HWND w, char* out, size_t n) {
    if (!w) {
        snprintf(out, n, "no window (desktop switch or lock screen)");
        return;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    char exe[MAX_PATH] = "unknown";
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[MAX_PATH] = {};
        DWORD len = MAX_PATH;
        if (QueryFullProcessImageNameW(p, 0, path, &len)) {
            const wchar_t* b = wcsrchr(path, L'\\');
            WideCharToMultiByte(CP_UTF8, 0, b ? b + 1 : path, -1, exe, sizeof(exe), nullptr, nullptr);
        }
        CloseHandle(p);
    }
    // Program and window class only: window titles can hold document names or typed text, and players post their logs.
    wchar_t cls[64] = {};
    GetClassNameW(w, cls, 64);
    char c8[128] = {};
    WideCharToMultiByte(CP_UTF8, 0, cls, -1, c8, sizeof(c8), nullptr, nullptr);
    snprintf(out, n, "%s (pid %lu), window class %s", exe, pid, c8);
}
// 1.3.3: release keys the game still holds after a focus loss it never saw (see g_gameDown). Lab command keyrelease 0/1 (default 1).
static std::atomic<bool> g_keyRelease{true};
static std::atomic<uint64_t> g_keysReleased{0};
static ULONGLONG g_releaseAt = 0, g_release2At = 0, g_closeStartAt = 0;  // pad thread only
static void KeyName(UINT vk, char* out, size_t n) {
    if (vk == VK_LWIN || vk == VK_RWIN) {
        snprintf(out, n, "%s Windows", vk == VK_LWIN ? "Left" : "Right");
        return;
    }
    const UINT scan = g_gameScan[vk].load();
    LONG lp = static_cast<LONG>((scan & 0xff) << 16) | ((scan & 0x100) ? (1 << 24) : 0);
    if (!scan) lp = static_cast<LONG>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC) << 16);
    wchar_t w[32] = {};
    if (GetKeyNameTextW(lp, w, 32) > 0) {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, out, static_cast<int>(n), nullptr, nullptr);
    } else {
        snprintf(out, n, "vk %02x", vk);
    }
}
static std::string HeldList() {
    std::string s;
    char k[40];
    for (UINT vk = 1; vk < 255; ++vk) {
        if (!((g_gameDown[vk / 64].load() >> (vk % 64)) & 1)) continue;
        KeyName(vk, k, sizeof(k));
        s += s.empty() ? "" : ", ";
        s += k;
    }
    static const char* const mb[5] = {"left mouse", "right mouse", "middle mouse", "mouse 4", "mouse 5"};
    for (int i = 0; i < 5; ++i) {
        if (g_gameMouseDown.load() & (1u << i)) {
            s += s.empty() ? "" : ", ";
            s += mb[i];
        }
    }
    return s.empty() ? "none" : s;
}
static void ReleaseStuckKeys(const char* why) {
    INPUT in[80] = {};
    int n = 0;
    std::string names, skipped;
    char k[40];
    for (UINT vk = 1; vk < 255 && n < 70; ++vk) {
        if (!((g_gameDown[vk / 64].load() >> (vk % 64)) & 1)) continue;
        if (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) continue;  // still really held: leave it
        KeyName(vk, k, sizeof(k));
        // A lone Windows key release opens the Start menu, a lone Alt release opens the window menu: forget those, never send them.
        if (vk == VK_LWIN || vk == VK_RWIN || vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU) {
            SetGameDown(vk, false, 0);
            skipped += skipped.empty() ? "" : ", ";
            skipped += k;
            continue;
        }
        UINT scan = g_gameScan[vk].load();
        if (!scan) scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
        INPUT& i = in[n++];
        i.type = INPUT_KEYBOARD;
        i.ki.wVk = static_cast<WORD>(vk);
        i.ki.wScan = static_cast<WORD>(scan & 0xff);
        i.ki.dwFlags = KEYEVENTF_KEYUP | KEYEVENTF_SCANCODE | ((scan & 0xff00) ? KEYEVENTF_EXTENDEDKEY : 0);
        SetGameDown(vk, false, 0);
        names += names.empty() ? "" : ", ";
        names += k;
    }
    static const int mvk[5] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};
    static const DWORD mup[5] = {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_XUP, MOUSEEVENTF_XUP};
    static const char* const mb[5] = {"left mouse", "right mouse", "middle mouse", "mouse 4", "mouse 5"};
    const bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
    for (int b = 0; b < 5; ++b) {
        if (!(g_gameMouseDown.load() & (1u << b))) continue;
        int phys = mvk[b];
        if (swapped && b < 2) phys = b == 0 ? VK_RBUTTON : VK_LBUTTON;  // GetAsyncKeyState reads physical buttons
        if (GetAsyncKeyState(phys) & 0x8000) continue;
        INPUT& i = in[n++];
        i.type = INPUT_MOUSE;
        i.mi.dwFlags = mup[b];
        i.mi.mouseData = b == 3 ? XBUTTON1 : b == 4 ? XBUTTON2 : 0;
        g_gameMouseDown.fetch_and(~(1u << b));
        names += names.empty() ? "" : ", ";
        names += mb[b];
    }
    if (n == 0 && skipped.empty()) return;
    const UINT sent = n ? SendInput(static_cast<UINT>(n), in, sizeof(INPUT)) : 0;
    g_keysReleased += static_cast<uint64_t>(n);
    Log("KEYS released %d stuck key%s %s: %s%s%s%s", n, n == 1 ? "" : "s", why, names.empty() ? "none" : names.c_str(),
        skipped.empty() ? "" : "; forgotten without sending: ", skipped.c_str(), sent == static_cast<UINT>(n) ? "" : " (SendInput refused some)");
}

// 1.3.3: Block Windows key (Options, BlockWinKey in the ini, Off by default). While on, VR on and the game really in front, a
// low-level keyboard hook swallows the Windows keys and Ctrl+Esc, so the Start menu cannot open over the game (Microsoft,
// "Disabling Shortcut Keys in Games"). The hook is only installed while the setting is on. Alt+Tab is left alone.
static std::atomic<bool> g_blockWinKey{false};
static std::atomic<bool> g_realFront{true};
static std::atomic<uint64_t> g_winBlocked{0}, g_winHookCalls{0}, g_winHookWin{0}, g_winLoops{0}, g_winMsgs{0};
static std::atomic<DWORD> g_winThreadId{0};
static HHOOK g_winHook = nullptr;
static LRESULT CALLBACK BlockWinProc(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION) {
        const KBDLLHOOKSTRUCT* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(l);
        ++g_winHookCalls;
        if (k->vkCode == VK_LWIN || k->vkCode == VK_RWIN) ++g_winHookWin;
        const bool down = w == WM_KEYDOWN || w == WM_SYSKEYDOWN;
        static bool winDown[2] = {false, false}, escDown = false;  // swallowed downs, so their releases are swallowed too
        static bool ctrl[2] = {false, false};  // Ctrl as this hook saw it (the async key state lags inside a low-level hook)
        if (k->vkCode == VK_LCONTROL || k->vkCode == VK_RCONTROL || k->vkCode == VK_CONTROL) ctrl[k->vkCode == VK_RCONTROL] = down;
        const bool active = g_blockWinKey.load() && g_xrSession.load() && g_realFront.load();
        if (k->vkCode == VK_LWIN || k->vkCode == VK_RWIN) {
            bool& d = winDown[k->vkCode == VK_RWIN];
            if (down && active) {
                if (!d) ++g_winBlocked;
                d = true;
                return 1;
            }
            if (!down && d) {
                d = false;
                return 1;
            }
        } else if (k->vkCode == VK_ESCAPE) {
            if (down && active && (ctrl[0] || ctrl[1])) {
                if (!escDown) ++g_winBlocked;
                escDown = true;
                return 1;
            }
            if (!down && escDown) {
                escDown = false;
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, code, w, l);
}
static DWORD WINAPI WinKeyThread(void*) {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&BlockWinProc), &self);
    uint64_t lastLogged = 0;
    g_winThreadId = GetCurrentThreadId();
    // Windows skips a low-level hook that does not answer in time, and the game keeps every core busy: at normal priority this
    // thread missed key events on RigB (build 136 test), so it runs at time-critical priority. It only wakes for keys and a 100 ms timer.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    SetTimer(nullptr, 0, 100, nullptr);
    for (;;) {
        const bool want = g_blockWinKey.load();
        if (want && !g_winHook) {
            g_winHook = SetWindowsHookExW(WH_KEYBOARD_LL, BlockWinProc, self, 0);
            if (g_winHook) {
                Log("WINKEY block on: the Windows key and Ctrl+Esc do nothing while VR runs with the game in front");
            } else {
                Log("WINKEY block could not start, error %lu", GetLastError());
                g_blockWinKey = false;
            }
        } else if (!want && g_winHook) {
            UnhookWindowsHookEx(g_winHook);
            g_winHook = nullptr;
            Log("WINKEY block off (%llu presses blocked)", static_cast<unsigned long long>(g_winBlocked.load()));
        }
        const uint64_t b = g_winBlocked.load();
        if (b != lastLogged && b <= 20) Log("WINKEY blocked a press (%llu so far)", static_cast<unsigned long long>(b));
        lastLogged = b;
        // A low-level hook runs on this thread's message loop: keep it pumping. A thread timer wakes it every 100 ms.
        ++g_winLoops;
        MSG m;
        if (GetMessageW(&m, nullptr, 0, 0) <= 0) return 0;
        ++g_winMsgs;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

// Second line of defence for Block Windows key: on RigB the low-level hook in the game's process saw no keys at all while the game
// was in front, unless another program's hook was newer in the chain (build 136, simulated keys; real keyboards not verified). So
// when the Start menu or Windows search takes the front from the game while the setting is on, close it at once with Esc; the
// front then goes back to the game and the stuck-key release runs.
static std::atomic<uint64_t> g_startClosed{0};
static bool IsStartMenu(HWND w) {
    if (!w) return false;
    wchar_t cls[64] = {};
    GetClassNameW(w, cls, 64);
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    wchar_t exe[MAX_PATH] = {};
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        DWORD len = MAX_PATH;
        QueryFullProcessImageNameW(p, 0, exe, &len);
        CloseHandle(p);
    }
    const wchar_t* b = wcsrchr(exe, L'\\');
    b = b ? b + 1 : exe;
    return _wcsicmp(b, L"StartMenuExperienceHost.exe") == 0 || _wcsicmp(b, L"SearchHost.exe") == 0 || _wcsicmp(b, L"SearchApp.exe") == 0 ||
           (_wcsicmp(b, L"explorer.exe") == 0 && wcscmp(cls, L"XamlExplorerHostIslandWindow") == 0);
}

static bool g_focusFront = true;  // pad thread only: the game's process really owns the foreground window
// Runs every 16 ms on the pad thread, VR or not.
static void FocusTick() {
    const ULONGLONG now = GetTickCount64();
    HWND g = g_gameWindow;
    if (!g) {
        static ULONGLONG lastFind = 0;
        if (now - lastFind < 1000) return;
        lastFind = now;
        EnumWindows(FindGameWindow, 0);
        g = g_gameWindow;
        if (!g) return;
    }
    const HWND f = RealForeground();
    DWORD pid = 0;
    if (f) GetWindowThreadProcessId(f, &pid);
    const bool front = pid == GetCurrentProcessId();
    static HWND lastF = reinterpret_cast<HWND>(-1);
    static int lines = 0;
    if (f != lastF) {
        const bool first = lastF == reinterpret_cast<HWND>(-1);
        const bool wasFront = g_focusFront;
        lastF = f;
        g_focusFront = front;
        g_realFront = front;
        if (front && !wasFront && !first) g_releaseAt = now + 150;  // give the game the front first, so the releases reach it
        if (!front && g_blockWinKey.load() && g_xrSession.load() && !(GetAsyncKeyState(VK_MENU) & 0x8000) && IsStartMenu(f)) g_closeStartAt = now + 60;  // Alt held: the Alt+Tab switcher, leave it
        // Changes between the game's own windows are not logged; at most 400 lines a session.
        if ((first || !front || !wasFront) && lines < 400) {
            ++lines;
            char d[400];
            DescribeWindow(f, d, sizeof(d));
            const char* what = first ? (front ? "game in front at start" : "game not in front at start")
                               : front ? "back to the game" : wasFront ? "LEFT the game" : "moved, game still not in front";
            Log("FOCUS %s: foreground is %s; focus losses hidden from the game so far %llu", what, d, static_cast<unsigned long long>(g_focusDropped.load()));
        }
    }
    if (g_closeStartAt && now >= g_closeStartAt) {
        g_closeStartAt = 0;
        if (!front && !(GetAsyncKeyState(VK_MENU) & 0x8000) && IsStartMenu(f)) {
            INPUT e[2] = {};
            e[0].type = e[1].type = INPUT_KEYBOARD;
            e[0].ki.wVk = e[1].ki.wVk = VK_ESCAPE;
            e[0].ki.wScan = e[1].ki.wScan = 0x01;
            e[1].ki.dwFlags = KEYEVENTF_KEYUP;
            SendInput(2, e, sizeof(INPUT));
            ++g_startClosed;
            Log("WINKEY closed the Start menu (Block Windows key is on), %llu so far", static_cast<unsigned long long>(g_startClosed.load()));
        }
    }
    if (g_releaseAt && now >= g_releaseAt) {
        g_releaseAt = 0;
        if (front) {
            if (g_keyRelease.load() && g_keepFocus.load()) ReleaseStuckKeys("after focus came back");
            g_release2At = now + 400;
        }
    }
    if (g_release2At && now >= g_release2At) {
        g_release2At = 0;
        if (front && g_keyRelease.load() && g_keepFocus.load()) ReleaseStuckKeys("after focus came back, second check");
    }
    const bool vr = g_xrSession.load();
    // Lock focus: only the foreground process may lock, so lock while really in front; Windows drops the lock on Alt or a click.
    static bool locked = false;
    static ULONGLONG lastLock = 0;
    const bool wantLock = g_lockFocus.load() && vr;
    if (wantLock && front) {
        if (!locked || g_focusRelock.exchange(false) || now - lastLock >= 1000) {
            lastLock = now;
            ++g_lockCalls;
            if (LockSetForegroundWindow(LSFW_LOCK)) {
                if (!locked) Log("FOCUS lock on: other programs cannot take the foreground from the game (Alt+Tab and clicks still can)");
                locked = true;
            } else {
                const DWORD e = GetLastError();
                if (locked && e == ERROR_ACCESS_DENIED) {
                    ++g_lockHeld;  // Windows refuses a second lock while the first still holds (RigB, build 135)
                } else if (g_lockFails.fetch_add(1) < 5) {
                    Log("FOCUS lock call failed, error %lu", e);
                }
            }
        }
    } else if (!wantLock && locked) {
        ++g_unlockCalls;
        const BOOL ok = LockSetForegroundWindow(LSFW_UNLOCK);
        locked = false;
        Log("FOCUS lock off (%s), unlock %s", !g_lockFocus.load() ? "setting Off" : "VR off", ok ? "done" : "not needed, Windows had dropped it");
    }
    // Lock mouse: while the game is really in front and the mod menu is closed, hold the pointer in a small box at the middle of
    // the game window when the game clips it itself (play), else in the window minus the taskbar (1.3.4 build 137).
    static ULONGLONG lastClip = 0;
    static int clipLines = 0;
    static bool areaLogged = false;
    const bool wantClip = g_lockMouse.load() && vr && front && !g_menuOpen.load();
    if (g_clipReleasedByWindow.exchange(false)) Log("MOUSE free (the game left the front)");
    if (wantClip) {
        if (!g_clipOn.load() || g_clipDirty.exchange(false) || now - lastClip >= 250) {
            lastClip = now;
            RECT r{};
            if (GetClientRect(g, &r) && r.right > r.left && r.bottom > r.top) {
                POINT pa{r.left, r.top}, pb{r.right, r.bottom};
                ClientToScreen(g, &pa);
                ClientToScreen(g, &pb);
                const RECT win{pa.x, pa.y, pb.x, pb.y};
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                const bool haveMon = GetMonitorInfoW(MonitorFromWindow(g, MONITOR_DEFAULTTONEAREST), &mi) != 0;
                if (!areaLogged && haveMon) {
                    areaLogged = true;
                    RECT tb{};
                    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
                    const bool haveTb = tray && GetWindowRect(tray, &tb);
                    Log("MOUSE screen: game window %ld,%ld to %ld,%ld; monitor %ld,%ld to %ld,%ld; work area (no taskbar) %ld,%ld to %ld,%ld; taskbar %s %ld,%ld to %ld,%ld",
                        win.left, win.top, win.right, win.bottom, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom,
                        mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom, haveTb ? (IsWindowVisible(tray) ? "visible" : "hidden") : "not found",
                        tb.left, tb.top, tb.right, tb.bottom);
                }
                const bool box = g_gameClips.load();
                RECT s{};
                if (box) {
                    LONG cx = (win.left + win.right) / 2, cy = (win.top + win.bottom) / 2;
                    if (haveMon) {  // keep the box on screen and off the taskbar, even for a window larger than the monitor
                        cx = std::clamp(cx, mi.rcWork.left + kClipBox / 2, mi.rcWork.right - kClipBox / 2);
                        cy = std::clamp(cy, mi.rcWork.top + kClipBox / 2, mi.rcWork.bottom - kClipBox / 2);
                    }
                    s = RECT{cx - kClipBox / 2, cy - kClipBox / 2, cx + kClipBox / 2, cy + kClipBox / 2};
                } else if (!haveMon || !IntersectRect(&s, &win, &mi.rcWork)) {
                    s = win;
                }
                const bool changed = !g_clipOn.load() || !EqualRect(&s, &g_lockRect) || box != g_lockBoxOn.load();
                RECT cur{};
                GetClipCursor(&cur);
                if (changed || !EqualRect(&cur, &s)) {
                    ++g_clipCalls;
                    if (!g_clipOn.load()) GetClipCursor(&g_clipBefore);
                    g_lockRect = s;
                    if (RealClip(&s)) {
                        const bool wasBox = g_lockBoxOn.exchange(box);
                        if (box && (!wasBox || !g_clipOn.load())) SetCursorPos((s.left + s.right) / 2, (s.top + s.bottom) / 2);
                        g_clipOn = true;
                        if (changed && clipLines < 200) {
                            ++clipLines;
                            Log("MOUSE locked to %s, screen %ld,%ld to %ld,%ld", box ? "a small box at the middle of the game window (game in play)" : "the game window minus the taskbar (game menu)",
                                s.left, s.top, s.right, s.bottom);
                        }
                    } else {
                        const DWORD e = GetLastError();
                        if (g_clipFails.fetch_add(1) < 5) Log("MOUSE lock call failed, error %lu", e);
                    }
                }
            }
        }
    } else if (g_clipOn.exchange(false)) {
        // Lock mouse no longer holds the pointer while the game is in front: give the game back its own clip; otherwise let the pointer go.
        const RECT gr = g_gameClipRect;
        RealClip(vr && front && g_gameClips.load() ? &gr : nullptr);
        g_lockBoxOn = false;
        ++g_unclipCalls;
        Log("MOUSE free (%s)", !g_lockMouse.load() ? "setting Off" : !vr ? "VR off" : !front ? "game not in front" : "mod menu open");
    }
}
static void LogFocusStats() {
    Log("FOCUS stats: game in front %s, focus losses hidden from the game %llu, game key events raw %llu messages %llu; Lock focus %s (lock calls %llu, held already %llu, failed %llu, unlock calls %llu); Lock mouse %s (clip calls %llu, failed %llu, release calls %llu, game clip calls %llu, swapped %llu, game clipping now %s)",
        g_focusFront ? "yes" : "NO", static_cast<unsigned long long>(g_focusDropped.load()), static_cast<unsigned long long>(g_gameKeysRaw.load()),
        static_cast<unsigned long long>(g_gameKeysMsg.load()), g_lockFocus.load() ? "On" : "Off", static_cast<unsigned long long>(g_lockCalls.load()),
        static_cast<unsigned long long>(g_lockHeld.load()), static_cast<unsigned long long>(g_lockFails.load()), static_cast<unsigned long long>(g_unlockCalls.load()), g_lockMouse.load() ? "On" : "Off",
        static_cast<unsigned long long>(g_clipCalls.load()), static_cast<unsigned long long>(g_clipFails.load()), static_cast<unsigned long long>(g_unclipCalls.load()),
        static_cast<unsigned long long>(g_gameClipCalls.load()), static_cast<unsigned long long>(g_gameClipSwapped.load()), g_gameClips.load() ? "yes" : "no");
    Log("FOCUS keys: stuck keys released %llu; Block Windows key %s (presses blocked %llu); the game holds now: %s", static_cast<unsigned long long>(g_keysReleased.load()),
        g_blockWinKey.load() ? "On" : "Off", static_cast<unsigned long long>(g_winBlocked.load()), HeldList().c_str());
}

static uint8_t* UiTexture(int i, int* w, int* h);
static void* TextureResource(uint8_t* tex, uint32_t* state);
static std::atomic<int> g_uiCount{1};
static std::atomic<bool> g_mirrorEye{true};

static void OnPresentForXr(void* backBuffer, unsigned bbW, unsigned bbH, int bbFormat) {
    if (!g_xrEyes) {
        XrOnPresentScreen(backBuffer, static_cast<int>(bbW), static_cast<int>(bbH), bbFormat);
        return;
    }
    std::lock_guard<std::mutex> l(g_eyesLock);
    if (g_eyes.size() < 2) return;
    // The engine rebuilds eye textures when graphics settings change. Send nothing until that has settled.
    const bool rebuilding = GetTickCount64() - g_rebuildTick.load() < 1500;
    void* res[2] = {rebuilding ? nullptr : EyeTexture(g_eyes[0]), rebuilding ? nullptr : EyeTexture(g_eyes[1])};
    {
        // Lab: does an eye's output texture change between presents (double buffering)? Counts changes and distinct pointers.
        static void* last[2] = {};
        static std::set<void*> seen[2];
        static uint64_t changes[2] = {}, presents = 0;
        ++presents;
        for (int e = 0; e < 2; ++e) {
            if (res[e] && res[e] != last[e]) {
                if (last[e]) ++changes[e];
                last[e] = res[e];
                if (seen[e].size() < 16) seen[e].insert(res[e]);
            }
        }
        if (g_labProbes && presents % 600 == 0) Log("EYE textures over %llu presents: left changed %llu times, %zu distinct; right %llu, %zu", presents, changes[0], seen[0].size(), changes[1], seen[1].size());
    }
    uint32_t st[2] = {};
    if (res[0] && res[1]) {
        SafeCopy(&st[0], EyeRecord(g_eyes[0]) + 0x28, 4);
        SafeCopy(&st[1], EyeRecord(g_eyes[1]) + 0x28, 4);
    }
    XrUiImage ui[3] = {};
    // 5 is the game's composite of its whole UI: HUD pieces from a parts sheet, reticle and menus. One image, so nothing doubles.
    const int ids[3] = {5, 3, 4};
    for (int i = 0; i < 3 && !rebuilding; ++i) {
        uint8_t* tex = UiTexture(ids[i], &ui[i].width, &ui[i].height);
        if (tex) ui[i].resource = TextureResource(tex, &ui[i].state);
    }
    ui[0].keepLast = g_skipMain.load() != 0 && !g_overlayFresh.exchange(false);
    {
        // Lab: dump the HUD image exactly when a fresh one is about to be copied.
        static std::atomic<int>& want = g_wantHudShot;
        if (!ui[0].keepLast && ui[0].resource && want.exchange(0)) {
            void* r[1] = {ui[0].resource};
            uint32_t st0[1] = {ui[0].state};
            static std::wstring path;
            path = g_dir + L"vrlab_shots\\hudshot.bmp";
            const wchar_t* paths[1] = {path.c_str()};
            Log("HUD shot queued: %s", CaptureRequest(r, st0, paths, 1) ? "yes" : "no");
        }
    }
    XrSetMirror(g_mirrorEye.load() ? backBuffer : nullptr);
    g_presentThreadId = GetCurrentThreadId();
    SeqNote('P');
    XrOnPresent(res, st, ui, g_uiCount.load());
    if (!g_rbShotName.empty() && XrRebuildResult() && res[0] && res[1]) {
        // Lab: the real eyes and the rebuilt one from the same frame, to compare.
        static std::wstring paths[4];
        const std::wstring base(g_rbShotName.begin(), g_rbShotName.end());
        paths[0] = g_dir + L"vrlab_shots\\" + base + L"_L.bmp";
        paths[1] = g_dir + L"vrlab_shots\\" + base + L"_R.bmp";
        paths[2] = g_dir + L"vrlab_shots\\" + base + L"_B.bmp";
        paths[3] = g_dir + L"vrlab_shots\\" + base + L"_A.bmp";  // the paired second rebuild, when on
        void* const alt = XrRebuildAltResult();
        void* r[4] = {res[0], res[1], XrRebuildResult(), alt};
        uint32_t s3[4] = {st[0], st[1], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
        const wchar_t* pp[4] = {paths[0].c_str(), paths[1].c_str(), paths[2].c_str(), paths[3].c_str()};
        Log("REBUILD shot: %s", CaptureRequest(r, s3, pp, alt ? 4 : 3) ? "queued" : "not ready");
        g_rbShotName.clear();
    }
}

static bool g_xrStarted = false;
static DWORD WINAPI XrStartThread(void* arg);
static void StartXr(int percent) {
    if (g_xrStarted) return;
    g_xrStarted = true;
    if (HANDLE t = CreateThread(nullptr, 0, XrStartThread, reinterpret_cast<void*>(static_cast<intptr_t>(percent)), 0, nullptr)) CloseHandle(t);
}

// ---- mod menu ----
// Opens with both sticks clicked and held half a second. Settings save to RiftApartVR.ini as they change.
// After the menu closes, the pad stays hidden from the game until every button and trigger is let go, so the B or stick press
// that closed it never reaches the game.
static std::atomic<bool> g_padSwallow{false};
static bool PadBlocked() { return g_menuOpen.load() || g_padSwallow.load(); }
#include "dualsense.inc"
static int g_menuRow = 0;
static int g_resolutionSetting = 100;
static bool g_skipLauncherSetting = true;
// ---- OFXR frame generation. A separate program in the ofxr folder, loaded at launch if chosen. Once loaded it takes changes
// live through the control functions it exports for other modules in the process, and its INI beside the DLL for 3X. ----
static int g_fgMode = 0;      // 0 off, 1 2X, 2 3X
static int g_fgPreset = 1;    // OFXR's numbers: 0 slow, 1 medium, 2 fast
static int g_fgScale = 2;     // OFXR's numbers: 0 full, 1 three quarters, 2 half, 3 quarter
static int g_fgType = 0;      // 0 optical flow, 1 FSR 3.1, 2 DLSS-G, 3 Hybrid
static int g_fgTypeAtLaunch = 0;
static bool g_overlapSetting = false;
static bool g_fgDirector = false;
struct OfxrSettingsV2 {
    uint32_t structSize;
    int32_t enabled, backend, preset, scale, backward, motionVectors, frameGeneration;
};
struct OfxrSnapshotV2 {
    uint32_t structSize, apiVersion;
    OfxrSettingsV2 desired;
    uint64_t revision;
    uint32_t sessions, pending, bypass, ready, errors;
    int32_t lastError;
    uint32_t providers;
};
struct OfxrGuideStats {
    uint32_t structSize, apiVersion;
    uint64_t published, depthPublications, invalidPublications, snapshotCopies, snapshotFailures, resolveCalls, resolveMissingStreams, resolveStalePairs, resolveQueueMismatches, matched, temporalRejections, invalidRejections, used, lastUsedPublication;
    uint32_t status;
    uint64_t fsrAttempts, fsrUsed, fsrFailures;
    uint32_t fsrStatus;
};
static HMODULE OfxrModule() { return GetModuleHandleW(L"XR_APILAYER_XRFrameBridge_diagnostic.dll"); }
static bool OfxrSnapshot(OfxrSnapshotV2* out) {
    const HMODULE m = OfxrModule();
    const auto get = m ? reinterpret_cast<int(*)(OfxrSnapshotV2*)>(GetProcAddress(m, "OFXR_GetControlSnapshotV2")) : nullptr;
    if (!get) return false;
    *out = {};
    out->structSize = sizeof(OfxrSnapshotV2);
    out->apiVersion = 2;
    out->desired.structSize = sizeof(OfxrSettingsV2);
    return get(out) != 0;
}
static void OfxrLogState(const char* when) {
    OfxrSnapshotV2 v;
    if (!OfxrSnapshot(&v)) {
        Log("FRAMEGEN %s: not loaded", when);
        return;
    }
    Log("FRAMEGEN %s: enabled %d type %d backend %d preset %d scale %d, revision %llu sessions %u pending %u bypass %u ready %u errors %u last error %d", when, v.desired.enabled, v.desired.frameGeneration, v.desired.backend, v.desired.preset, v.desired.scale, static_cast<unsigned long long>(v.revision), v.sessions, v.pending, v.bypass, v.ready, v.errors, v.lastError);
    if (const auto stats = reinterpret_cast<int(*)(OfxrGuideStats*)>(GetProcAddress(OfxrModule(), "OFXR_GetDlssGuideStatisticsV2"))) {
        OfxrGuideStats g{};
        g.structSize = sizeof(g);
        g.apiVersion = 2;
        if (stats(&g)) Log("FRAMEGEN guides: published %llu with depth %llu invalid %llu, resolve calls %llu missing %llu stale %llu, matched %llu used %llu, status %u, fsr attempts %llu used %llu failures %llu status %u", g.published, g.depthPublications, g.invalidPublications, g.resolveCalls, g.resolveMissingStreams, g.resolveStalePairs, g.matched, g.used, g.status, g.fsrAttempts, g.fsrUsed, g.fsrFailures, g.fsrStatus);
    }
}
// Director pacing hung the render thread for good on RigB: at the title if on from launch, and seconds after a switch in the world.
// RigB's null driver may be why: not known. So every launch starts on Framework, Director is only asked for in the world, and the
// menu's choice is saved only after it has run for 30 s, so a freeze cannot bring itself back at the next launch.
static void OfxrPacingUpdate() {
    const HMODULE m = OfxrModule();
    const auto request = m ? reinterpret_cast<int(*)(int)>(GetProcAddress(m, "OFXR_RequestPacingV1")) : nullptr;
    if (!request) return;
    const int want = g_fgDirector && g_xrEyes.load() && !g_vendorNow.load() ? 1 : 0;
    static int current = -1;
    if (want == current) return;
    current = want;
    Log("FRAMEGEN pacing %s, accepted %d", want ? "Director" : "Framework", request(want));
}
static void SaveSetting(const wchar_t* name, int value);
static void OfxrPacingTick() {
    static ULONGLONG since = 0;
    static bool saved = false;
    const bool on = g_fgDirector && OfxrModule() && g_xrEyes.load() && !g_vendorNow.load();
    if (!on) {
        since = 0;
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (!since) since = now;
    if (!saved && now - since > 30000) {
        saved = true;
        SaveSetting(L"FrameGenDirector", 1);
        Log("FRAMEGEN Director ran 30 s, saved");
    }
}
// Live when OFXR is loaded. 3X only exists on its 0.2.14 route, backend 3, so the mode picks the route too.
static void OfxrApply() {
    const HMODULE m = OfxrModule();
    const auto request = m ? reinterpret_cast<int(*)(const OfxrSettingsV2*)>(GetProcAddress(m, "OFXR_RequestControlV2")) : nullptr;
    if (!request) {
        Log("FRAMEGEN mode %d saved for next launch: OFXR is not loaded", g_fgMode);
        return;
    }
    // Hybrid can only be chosen or left at a launch: OFXR's control functions do not carry it.
    if (g_fgType == 3 || g_fgTypeAtLaunch == 3) {
        Log("FRAMEGEN Hybrid involved, saved for next launch");
        if (g_fgTypeAtLaunch != 3 || g_fgType != 3) return;
    }
    const bool triple = g_fgMode == 2 && (g_fgType == 0 || g_fgType == 2);
    const std::wstring ini = g_dir + L"ofxr\\ofxr_bridge.ini";
    WritePrivateProfileStringW(L"ofxr", L"deep_pipeline", L"1", ini.c_str());
    WritePrivateProfileStringW(L"ofxr", L"triple_frame_gen", triple ? L"1" : L"0", ini.c_str());
    OfxrSettingsV2 c{};
    c.structSize = sizeof(c);
    c.enabled = g_fgMode != 0 && !g_alternateNow.load();
    c.backend = g_fgType == 3 ? 0 : triple ? 3 : 2;
    c.frameGeneration = g_fgType == 1 ? 1 : g_fgType == 2 ? 2 : 0;
    c.preset = g_fgPreset;
    c.scale = g_fgScale;
    const int ok = request(&c);
    Log("FRAMEGEN asked mode %d type %d preset %d scale %d, accepted %d", g_fgMode, g_fgType, g_fgPreset, g_fgScale, ok);
}
static float g_hudDistanceSetting = 2.0f;
static std::wstring g_iniPath;
static std::vector<uint32_t> g_menuImage;
// ---- mod menu, build 99: tabs, a short explanation of the chosen row, and a click for each action (after PragmataVR). ----
// LB/RB or LT/RT change tab, D-pad up/down choose, left/right or A change, B or both sticks close.
static const int kMenuW = 1024, kMenuH = 800;
enum MenuItem {
    kItemRecenter, kItemWorldScale, kItemPitch, kItemHudDistance, kItemSkipLauncher,
    kItemFrameGen, kItemFgType, kItemFgQuality, kItemFgDetail, kItemStereo, kItemResolution, kItemOptimizeGame,
    kItemVendor, kItemAimDot, kItemCutscenes, kItemPicture, kItemMenuSound, kItemHeat, kItemLockFocus, kItemLockMouse, kItemBlockWin,
    kItemSnapshot, kItemFgPacing, kItemFrameHandoff,
};
struct MenuTab {
    const wchar_t* name;
    std::vector<MenuItem> items;
};
static const MenuTab kTabs[] = {
    {L"GENERAL", {kItemRecenter, kItemWorldScale, kItemPitch, kItemHudDistance, kItemSkipLauncher}},
    {L"PERFORMANCE", {kItemStereo, kItemResolution, kItemFrameGen, kItemFgType, kItemFgQuality, kItemFgDetail, kItemOptimizeGame}},
    {L"OPTIONS", {kItemVendor, kItemAimDot, kItemCutscenes, kItemHeat, kItemPicture, kItemMenuSound, kItemLockFocus, kItemLockMouse, kItemBlockWin}},
    {L"DEVELOPER", {kItemSnapshot, kItemFgPacing, kItemFrameHandoff}},
};
static const int kTabCount = static_cast<int>(sizeof(kTabs) / sizeof(kTabs[0]));
static int g_menuTab = 0;
static std::atomic<int> g_menuSound{2};  // 0 off, 1 low, 2 medium, 3 high
static std::atomic<bool> g_frameHandoffXr{false};

static void SaveSetting(const wchar_t* name, int value) {
    WritePrivateProfileStringW(L"VR", name, std::to_wstring(value).c_str(), g_iniPath.c_str());
}

// ---- menu sounds: short tones made here, played from memory, so nothing extra ships. ----
enum MenuSoundKind { kSoundMove, kSoundChange, kSoundTab, kSoundOpen, kSoundClose, kSoundRefuse, kSoundCount };
static void MenuSound(MenuSoundKind kind) {
    const int level = g_menuSound.load();
    if (level <= 0) return;
    static std::vector<uint8_t> cache[kSoundCount][4];
    std::vector<uint8_t>& wav = cache[kind][level];
    if (wav.empty()) {
        const int rate = 22050;
        // Start and end pitch (Hz) and length (ms) of each sound: a soft tick, a brighter tick, a two-step sweep, rising and falling chimes.
        static const float spec[kSoundCount][3] = {{1500, 1500, 22}, {2100, 2300, 26}, {1200, 1900, 46}, {700, 1500, 90}, {1500, 700, 90}, {320, 260, 70}};
        static const float amp[4] = {0, 0.10f, 0.22f, 0.40f};
        const int n = static_cast<int>(rate * spec[kind][2] / 1000);
        std::vector<int16_t> pcm(n);
        double phase = 0;
        for (int i = 0; i < n; ++i) {
            const double t = static_cast<double>(i) / n;
            const double f = spec[kind][0] + (spec[kind][1] - spec[kind][0]) * t;
            phase += 2 * 3.14159265358979 * f / rate;
            const double env = (i < 40 ? i / 40.0 : 1.0) * exp(-4.0 * t);
            pcm[i] = static_cast<int16_t>(32767 * amp[level] * env * (sin(phase) + 0.25 * sin(2 * phase)) / 1.25);
        }
        const uint32_t dataBytes = static_cast<uint32_t>(n * 2);
        wav.resize(44 + dataBytes);
        auto put32 = [&](size_t at, uint32_t v) { memcpy(&wav[at], &v, 4); };
        auto put16 = [&](size_t at, uint16_t v) { memcpy(&wav[at], &v, 2); };
        memcpy(&wav[0], "RIFF", 4);
        put32(4, 36 + dataBytes);
        memcpy(&wav[8], "WAVEfmt ", 8);
        put32(16, 16);
        put16(20, 1);
        put16(22, 1);
        put32(24, rate);
        put32(28, rate * 2);
        put16(32, 2);
        put16(34, 16);
        memcpy(&wav[36], "data", 4);
        put32(40, dataBytes);
        memcpy(&wav[44], pcm.data(), dataBytes);
    }
    PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

// Frame generation and alternate eye exclude each other. A row that cannot be used now says why instead of its own explanation.
static const wchar_t* MenuItemBlocked(MenuItem item) {
    switch (item) {
    case kItemFrameGen:
        if (g_alternateSetting) return L"Not available with Clank's Space & Frame Warp. Turn it Off first.";
        break;
    case kItemFgType:
    case kItemFgQuality:
    case kItemFgDetail:
        if (g_alternateSetting) return L"Not available with Clank's Space & Frame Warp. Turn it Off first.";
        if (g_fgMode == 0) return L"Only used with frame generation. Turn Frame generation on first.";
        break;
    case kItemFgPacing:
        if (g_alternateSetting || g_fgMode == 0) return L"Only used with frame generation.";
        break;
    case kItemStereo:
        if (g_fgMode != 0) return L"Not available while Frame generation is on. Turn Frame generation off first.";
        break;
    default:
        break;
    }
    return nullptr;
}

// Name, value and a short explanation of one item.
static void MenuItemText(MenuItem item, wchar_t (&name)[64], wchar_t (&value)[64], const wchar_t** tip) {
    value[0] = 0;
    *tip = L"";
    switch (item) {
    case kItemRecenter:
        wcscpy_s(name, L"Recenter view");
        *tip = g_menuDs.load() ? L"Press Cross to make the way you face now the front. SteamVR's own recenter does the same." : L"Press A to make the way you face now the front. SteamVR's own recenter does the same.";
        break;
    case kItemWorldScale:
        wcscpy_s(name, L"World scale");
        swprintf_s(value, L"%d%%", static_cast<int>(g_worldScale.load() * 100 + 0.5f));
        *tip = L"How big the world feels. Higher makes it a miniature around you.";
        break;
    case kItemPitch:
        wcscpy_s(name, L"Decoupled pitch");
        wcscpy_s(value, g_levelCamera == 0 ? L"Off" : g_levelCamera == 1 ? L"On" : L"Auto");
        *tip = L"On keeps the world level and only turns you with the camera. Off lets the camera tilt the world too. Auto stays level except on gravity walls.";
        break;
    case kItemHudDistance:
        wcscpy_s(name, L"HUD distance");
        swprintf_s(value, L"%.2f m", g_hudDistanceSetting);
        *tip = L"How far away the HUD panel sits. It grows with distance, so it stays the same size to your eye.";
        break;
    case kItemSkipLauncher:
        wcscpy_s(name, L"Skip the launcher window");
        wcscpy_s(value, g_skipLauncherSetting ? L"On" : L"Off");
        *tip = L"Goes straight past the game's launcher window. Takes effect at the next launch.";
        break;
    case kItemResolution: {
        wcscpy_s(name, L"Resolution (needs game restart)");
        const int next = g_resNext.load(), active = g_resActive.load();
        if (next != active) swprintf_s(value, 64, L"%d%% after restart", next);
        else swprintf_s(value, 64, L"%d%%", next);
        int aw = g_forceW.load(), ah = g_forceH.load(), nw = 0, nh = 0;
        EyeSizeFor(next, &nw, &nh);
        static wchar_t text[256];
        swprintf_s(text, L"100%% is the resolution your headset asks for. Running now: %d x %d per eye (%d%%). Next launch: %d x %d per eye (%d%%). This setting does not take effect until you restart the game.", aw, ah, active, nw, nh, next);
        *tip = text;
        break;
    }
    case kItemFrameGen: {
        wcscpy_s(name, L"Frame generation");
        OfxrSnapshotV2 v;
        const bool loaded = OfxrSnapshot(&v);
        const bool threeX = g_fgMode == 2 && g_fgType != 1 && g_fgType != 3;
        swprintf_s(value, L"%ls%ls", g_fgMode == 0 || g_alternateSetting ? L"Off" : threeX ? L"3X" : L"2X", g_fgMode == 0 || g_alternateSetting ? L"" : !loaded ? L" next launch" : v.errors ? L" failed" : L"");
        *tip = L"Adds made-up frames between real ones, using OFXR. Costs some latency. Not with Clank's Space & Frame Warp. Turning it on from Off needs a restart. Off works at once; a restart frees its last bit of cost.";
        break;
    }
    case kItemFgType: {
        static const wchar_t* const types[4] = {L"Optical flow", L"Optical flow", L"DLSS-G", L"Hybrid"};
        wcscpy_s(name, L"Frame generation type");
        OfxrSnapshotV2 v;
        const bool notLive = !OfxrSnapshot(&v) || g_fgType != g_fgTypeAtLaunch && (g_fgType == 3 || g_fgTypeAtLaunch == 3);
        swprintf_s(value, L"%ls%ls", types[g_fgType], notLive && g_fgMode != 0 ? L" next launch" : L"");
        if (g_fgType == 2) *tip = L"DLSS-G: NVIDIA's frame generation. Needs an RTX 40 or 50 card and DLSS chosen in the game's graphics menu. Leave the game's own Frame Generation off. Costs more than optical flow.";
        else if (g_fgType == 3) *tip = L"Hybrid: optical flow helped by the game's own motion vectors, for cleaner moving edges. Needs DLSS chosen in the game's graphics menu. Takes effect at the next launch.";
        else *tip = L"Optical flow: tracks motion in the picture itself. Works on any card and with any upscaler. The usual choice.";
        break;
    }
    case kItemFgQuality:
        wcscpy_s(name, L"Optical flow quality");
        wcscpy_s(value, g_fgPreset == 2 ? L"Fast" : g_fgPreset == 1 ? L"Medium" : L"Slow");
        *tip = L"Slow tracks motion best and costs the most.";
        break;
    case kItemFgDetail:
        wcscpy_s(name, L"Optical flow detail");
        wcscpy_s(value, g_fgScale == 0 ? L"100%" : g_fgScale == 1 ? L"75%" : g_fgScale == 2 ? L"50%" : L"25%");
        *tip = L"Resolution of the motion tracking. Lower is cheaper and a little less precise.";
        break;
    case kItemStereo:
        wcscpy_s(name, L"Clank's Space & Frame Warp");
        wcscpy_s(value, !g_alternateSetting ? L"Off" : L"Depth Based");
        *tip = L"Draws one eye each frame and rebuilds the other from its own last picture, moved with depth and the game's motion: a big speed-up. Off draws both eyes every frame. Not with frame generation.";
        break;
    case kItemOptimizeGame:
        wcscpy_s(name, L"Optimize game graphics for frame rate");
        if (g_gsLiveOk.load()) {
            const ULONGLONG at = g_gsAppliedAt.load();
            wcscpy_s(value, g_gsRestart.load() ? L"Restart the game to finish" : at && GetTickCount64() - at < 4000 ? L"Done" : g_menuDs.load() ? L"Press Cross" : L"Press A");
            *tip = L"Sets the game's own graphics for VR: ray tracing, frame generation, ambient occlusion, reflections, depth of field, bloom, vignette, chromatic aberration, film grain, motion blur, lens flares, screen effects and screen shake off; shadows, detail, traffic, hair and particles low; textures Medium. Most apply right away; ray tracing, frame generation, textures and shadows change when you restart the game.";
        } else {
            wcscpy_s(value, GetPrivateProfileIntW(L"VR", L"OptimizeGameSettings", 0, g_iniPath.c_str()) != 0 ? L"At next launch" : L"Press A");
            *tip = L"Sets the game's own graphics for VR: ray tracing, frame generation, ambient occlusion, reflections, depth of field, bloom, vignette, chromatic aberration, film grain, motion blur, lens flares, screen effects and screen shake off; shadows, detail, traffic, hair and particles low; textures Medium. Takes effect when you restart the game. Press A again to cancel.";
        }
        break;
    case kItemVendor:
        wcscpy_s(name, L"Vendor screen up close");
        wcscpy_s(value, g_vendorOn ? L"On" : L"Off");
        *tip = L"When the game zooms onto a shop screen, it fills your view. Off leaves it in the world.";
        break;
    case kItemAimDot:
        wcscpy_s(name, L"Aim dot");
        wcscpy_s(value, g_aimDot == 0 ? L"Off" : g_aimDot == 1 ? L"While aiming" : L"Always");
        *tip = L"A small ring in the world where your shots go.";
        break;
    case kItemCutscenes: {
        static const wchar_t* const rules[3] = {L"Zoomed shots", L"All cutscenes", L"Never (can hang)"};
        wcscpy_s(name, L"Cutscenes on a screen");
        wcscpy_s(value, rules[g_cutsceneCamera.load() % 3]);
        *tip = L"Zoomed shots puts very zoomed in cutscene shots on a screen and avoids a GPU hang at one scripted ride. All puts every cutscene on a screen.";
        break;
    }
    case kItemPicture: {
        static const wchar_t* const modes[3] = {L"Auto", L"Steady", L"Panel"};
        const int mode = XrPictureGet();
        const bool steady = XrPictureSteady();
        wcscpy_s(name, L"Picture");
        if (mode == 0) swprintf_s(value, 64, L"Auto (%ls)", steady ? L"Steady" : L"Panel");
        else wcscpy_s(value, modes[mode % 3]);
        wchar_t rt[128] = {};
        MultiByteToWideChar(CP_UTF8, 0, XrRuntimeName(), -1, rt, 127);
        static wchar_t text[360];
        swprintf_s(text, L"How the HUD, menus and title screens reach your headset. Steady draws them into each eye, for runtimes that stretch them when you turn your head. Panel sends them separately. Auto: Steady on Virtual Desktop, Panel elsewhere. Detected: %ls. In use now: %ls.", rt[0] ? rt : L"unknown", steady ? L"Steady (projection layer)" : L"Panel (quad layers)");
        *tip = text;
        break;
    }
    case kItemHeat:
        wcscpy_s(name, L"Heat Distortion Effect");
        wcscpy_s(value, g_heatEffect.load() ? L"On" : L"Off");
        *tip = L"The wavy heat shimmer the game puts over hot places such as lava. It bends the world as you look around, which is uncomfortable in VR. Off removes it from your view.";
        break;
    case kItemLockFocus:
        wcscpy_s(name, L"Lock focus");
        wcscpy_s(value, g_lockFocus.load() ? L"On" : L"Off");
        *tip = L"For keyboard and mouse. Stops other programs and pop-ups from taking Windows focus away from the game, which can leave your keys going to another window. Alt+Tab and the Windows key still work.";
        break;
    case kItemLockMouse:
        wcscpy_s(name, L"Lock mouse");
        wcscpy_s(value, g_lockMouse.load() ? L"On" : L"Off");
        *tip = L"For keyboard and mouse. Holds the mouse pointer at the middle of the game window while you play, so a click cannot land on the taskbar or another window and take your keys away. Let go while this menu is open and when you Alt+Tab away.";
        break;
    case kItemBlockWin:
        wcscpy_s(name, L"Block Windows key");
        wcscpy_s(value, g_blockWinKey.load() ? L"On" : L"Off");
        *tip = L"For keyboard and mouse. Stops the Windows key and Ctrl+Esc from opening the Start menu while you play in VR. The Start menu takes your keys away from the game. Alt+Tab still works.";
        break;
    case kItemMenuSound: {
        static const wchar_t* const levels[4] = {L"Off", L"Low", L"Medium", L"High"};
        wcscpy_s(name, L"Menu sound");
        wcscpy_s(value, levels[g_menuSound.load() & 3]);
        *tip = L"The click this menu makes.";
        break;
    }
    case kItemSnapshot:
        wcscpy_s(name, L"Snapshot in 2 seconds");
        *tip = g_menuDs.load() ? L"Press Cross, close the menu, and the mod saves pictures of what it is showing, for reporting a problem." : L"Press A, close the menu, and the mod saves pictures of what it is showing, for reporting a problem.";
        break;
    case kItemFgPacing:
        wcscpy_s(name, L"Frame generation pacing");
        wcscpy_s(value, g_fgDirector ? L"Director" : L"Framework");
        *tip = L"Director can lower latency with frame generation but has frozen the game on one PC. Every launch starts on Framework.";
        break;
    case kItemFrameHandoff:
        wcscpy_s(name, L"Hand frames to SteamVR from");
        wcscpy_s(value, g_frameHandoffXr.load() ? L"XR thread (test)" : L"Render thread");
        *tip = L"Test. XR thread lets the game start drawing the next frame while SteamVR takes the last one. Can help with frame generation.";
        break;
    }
}

// Draws the menu with GDI into a top-down buffer, then gives it to the headset as RGBA.
// Styling after the game's own menus: deep blue panel, a slanted tab in gold for the open section, cyan selection, thin row lines.
static void MenuDraw() {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kMenuW;
    bi.bmiHeader.biHeight = -kMenuH;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) {
        DeleteDC(dc);
        return;
    }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    auto fill = [&](int l, int t, int r, int b, COLORREF c) {
        RECT rc{l, t, r, b};
        HBRUSH br = CreateSolidBrush(c);
        FillRect(dc, &rc, br);
        DeleteObject(br);
    };
    auto poly = [&](const POINT* pts, int n, COLORREF c) {
        HBRUSH br = CreateSolidBrush(c);
        HGDIOBJ ob = SelectObject(dc, br);
        HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
        Polygon(dc, pts, n);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(br);
    };
    const COLORREF cyan = RGB(40, 216, 232), gold = RGB(250, 196, 64), ink = RGB(8, 22, 52), pale = RGB(214, 228, 245);
    for (int y = 0; y < kMenuH; ++y) {
        const int t = y * 255 / kMenuH;
        fill(0, y, kMenuW, y + 1, RGB(8 + t / 40, 14 + t / 18, 52 + t / 5));
    }
    HFONT tabFont = CreateFontW(38, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift");
    HFONT rowFont = CreateFontW(36, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift");
    HFONT tipFont = CreateFontW(31, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift");
    HFONT smallFont = CreateFontW(26, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Bahnschrift");
    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ oldFont = SelectObject(dc, tabFont);
    // Tabs: the open one is a slanted blue tab with gold letters, the others plain.
    const int tabTop = 24, tabBottom = 92, tabW = (kMenuW - 48) / kTabCount;
    for (int t = 0; t < kTabCount; ++t) {
        const int l = 24 + t * tabW, r = l + tabW;
        if (t == g_menuTab) {
            const POINT tab[] = {{l, tabTop}, {r - 24, tabTop}, {r, tabTop + 24}, {r, tabBottom}, {l, tabBottom}};
            poly(tab, 5, RGB(14, 72, 142));
        }
        SetTextColor(dc, t == g_menuTab ? gold : RGB(122, 154, 196));
        RECT a{l, tabTop, r - 8, tabBottom};
        DrawTextW(dc, kTabs[t].name, -1, &a, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
    }
    fill(0, tabBottom, kMenuW, tabBottom + 3, cyan);
    // Rows.
    const MenuTab& tab = kTabs[g_menuTab];
    const int rowTop = 116, rowH = 46;  // room for nine rows (Options has nine since 1.3.3 build 136)
    SelectObject(dc, rowFont);
    const wchar_t* tip = L"";
    for (size_t i = 0; i < tab.items.size(); ++i) {
        const int top = rowTop + static_cast<int>(i) * rowH;
        const bool sel = static_cast<int>(i) == g_menuRow;
        wchar_t name[64], value[64];
        const wchar_t* t = L"";
        MenuItemText(tab.items[i], name, value, &t);
        const wchar_t* const blocked = MenuItemBlocked(tab.items[i]);
        if (sel) {
            tip = blocked ? blocked : t;
            fill(28, top, kMenuW - 28, top + rowH - 6, cyan);
            const POINT mark[] = {{14, top + 11}, {24, top + 25}, {14, top + 39}};
            poly(mark, 3, gold);
        } else {
            fill(48, top + rowH - 4, kMenuW - 48, top + rowH - 3, RGB(40, 78, 130));
        }
        SetTextColor(dc, blocked ? (sel ? RGB(70, 98, 120) : RGB(92, 112, 140)) : sel ? ink : pale);
        RECT a{48, top, kMenuW - 48, top + rowH - 6};
        DrawTextW(dc, name, -1, &a, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
        if (value[0]) {
            wchar_t shown[72];
            swprintf_s(shown, sel && !blocked ? L"\u2039  %ls  \u203a" : L"%ls", value);
            DrawTextW(dc, shown, -1, &a, DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
        }
    }
    // The chosen row's explanation, in a box under the rows.
    const int tipTop = rowTop + 9 * rowH + 8, tipBottom = kMenuH - 70;
    fill(28, tipTop, kMenuW - 28, tipBottom, RGB(10, 30, 78));
    fill(28, tipTop, 34, tipBottom, gold);
    SelectObject(dc, tipFont);
    SetTextColor(dc, RGB(226, 236, 250));
    RECT tr{56, tipTop + 18, kMenuW - 52, tipBottom - 14};
    DrawTextW(dc, tip, -1, &tr, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
    // Controls.
    SelectObject(dc, smallFont);
    SetTextColor(dc, RGB(150, 182, 214));
    RECT help{24, kMenuH - 64, kMenuW - 24, kMenuH - 16};
    DrawTextW(dc, g_menuKeys.load() ? (g_menuKey.load() == VK_INSERT ? L"PgUp / PgDn or Q / E: section     Arrows: choose and change     Enter: select     Esc or Insert: close" : L"PgUp / PgDn or Q / E: section     Arrows: choose and change     Enter: select     Esc: close") : g_menuDs.load() ? L"L1 / R1 or L2 / R2: section     D-pad: choose and change     Cross: select     Circle: close" : L"LB / RB or LT / RT: section     D-pad: choose and change     A: select     B: close", -1, &help, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
    RECT ver{24, 0, kMenuW - 24, 22};
    SetTextColor(dc, RGB(96, 124, 168));
    DrawTextW(dc, L"RIFT APART VR " MOD_VERSION_W, -1, &ver, DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
    GdiFlush();
    g_menuImage.resize(static_cast<size_t>(kMenuW) * kMenuH);
    const uint32_t* src = static_cast<const uint32_t*>(bits);
    for (size_t i = 0; i < g_menuImage.size(); ++i) {
        const uint32_t p = src[i];
        g_menuImage[i] = 0xff000000u | ((p & 0xff) << 16) | (p & 0xff00) | ((p >> 16) & 0xff);
    }
    SelectObject(dc, oldFont);
    SelectObject(dc, oldBmp);
    DeleteObject(tabFont);
    DeleteObject(rowFont);
    DeleteObject(tipFont);
    DeleteObject(smallFont);
    DeleteObject(bmp);
    DeleteDC(dc);
    XrMenuShow(g_menuImage.data(), kMenuW, kMenuH);
}

static void MenuClose() {
    g_padSwallow = true;
    g_menuOpen = false;
    XrMenuHide();
    MenuSound(kSoundClose);
    Log("MENU closed");
}

static void MenuOpen() {
    g_menuOpen = true;
    MenuDraw();
    MenuSound(kSoundOpen);
    Log("MENU open");
}

static void MenuTabStep(int dir) {
    g_menuTab = (g_menuTab + (dir < 0 ? kTabCount - 1 : 1)) % kTabCount;
    g_menuRow = 0;
    MenuSound(kSoundTab);
    MenuDraw();
}

static void MenuRowStep(int dir) {
    const int n = static_cast<int>(kTabs[g_menuTab].items.size());
    g_menuRow = (g_menuRow + (dir < 0 ? n - 1 : 1)) % n;
    MenuSound(kSoundMove);
    MenuDraw();
}

static DWORD WINAPI SnapshotThread(void*);
// dir: -1 or 1 changes the value, 0 is A (actions run, choices step forward).
static void MenuChange(int dir) {
    const MenuItem item = kTabs[g_menuTab].items[std::clamp(g_menuRow, 0, static_cast<int>(kTabs[g_menuTab].items.size()) - 1)];
    const int step = dir < 0 ? -1 : 1;
    if (MenuItemBlocked(item)) {
        MenuSound(kSoundRefuse);
        Log("MENU item %d is not available now", static_cast<int>(item));
        return;
    }
    switch (item) {
    case kItemRecenter:
        if (dir != 0) return;
        g_wantRecenter = true;
        XrRecenterScreen();
        Log("MENU recenter");
        break;
    case kItemWorldScale: {
        const int v = std::clamp(static_cast<int>(g_worldScale.load() * 100 + 0.5f) + step * 25, 100, 1000);
        g_worldScale = v / 100.0f;
        SaveSetting(L"WorldScalePercent", v);
        break;
    }
    case kItemPitch:
        g_levelCamera = (g_levelCamera.load() + (step < 0 ? 2 : 1)) % 3;
        SaveSetting(L"LevelCamera", g_levelCamera.load());
        break;
    case kItemHudDistance:
        g_hudDistanceSetting = std::clamp(g_hudDistanceSetting + step * 0.25f, 1.0f, 5.0f);
        XrSetHud(2.2f * g_hudDistanceSetting / 2.0f, g_hudDistanceSetting, 0.1f);
        SaveSetting(L"HudDistanceCm", static_cast<int>(g_hudDistanceSetting * 100 + 0.5f));
        break;
    case kItemSkipLauncher:
        g_skipLauncherSetting = !g_skipLauncherSetting;
        SaveSetting(L"SkipLauncher", g_skipLauncherSetting ? 1 : 0);
        break;
    case kItemResolution: {
        const int rounded = (g_resNext.load() + 2) / 5 * 5;
        g_resNext = std::clamp(rounded + step * 5, 50, 200);
        SaveSetting(L"Resolution", g_resNext.load());
        break;
    }
    case kItemFrameGen:
        g_fgMode = (g_fgMode + (step < 0 ? 2 : 1)) % 3;
        SaveSetting(L"FrameGen", g_fgMode);
        OfxrApply();
        break;
    case kItemFgType:
        {
            // Optical flow (0), DLSS-G (2), Hybrid (3). FSR 3.1 (1) made no frames and was removed in build 102.
            static const int order[3] = {0, 2, 3};
            int i = 0;
            for (int k = 0; k < 3; ++k) if (order[k] == g_fgType) i = k;
            g_fgType = order[(i + (step < 0 ? 2 : 1)) % 3];
        }
        SaveSetting(L"FrameGenType", g_fgType);
        if (g_fgMode) OfxrApply();
        break;
    case kItemFgQuality:
        g_fgPreset = (g_fgPreset + (step < 0 ? 1 : 2)) % 3;
        SaveSetting(L"FrameGenQuality", g_fgPreset);
        if (g_fgMode) OfxrApply();
        break;
    case kItemFgDetail:
        g_fgScale = (g_fgScale + (step < 0 ? 1 : 3)) % 4;
        SaveSetting(L"FrameGenDetail", g_fgScale);
        if (g_fgMode) OfxrApply();
        break;
    case kItemStereo: {
        // Off or Depth Based. The plain alternate eye (Basic) was removed from the menu in 1.14 (Steve, 2026-11-08).
        (void)step;
        const bool on = !g_alternateSetting;
        g_alternateSetting = on;
        g_rebuildSetting = on;
        SaveSetting(L"AlternateEye", on ? 2 : 0);
        XrRebuildSetMode(on ? 1 : 0);
        break;
    }
    case kItemOptimizeGame:
        if (dir != 0) return;
        if (g_gsLiveOk.load()) {
            g_gsWanted = 2;
            g_gsAppliedAt = GetTickCount64();
            Log("MENU optimize game settings now");
        } else {
            SaveSetting(L"OptimizeGameSettings", GetPrivateProfileIntW(L"VR", L"OptimizeGameSettings", 0, g_iniPath.c_str()) != 0 ? 0 : 1);
        }
        break;
    case kItemVendor:
        g_vendorOn = !g_vendorOn;
        SaveSetting(L"VendorScreen", g_vendorOn ? 1 : 0);
        break;
    case kItemAimDot:
        g_aimDot = (g_aimDot.load() + (step < 0 ? 2 : 1)) % 3;
        SaveSetting(L"AimDot", g_aimDot.load());
        break;
    case kItemCutscenes:
        g_cutsceneCamera = (g_cutsceneCamera.load() + (step < 0 ? 2 : 1)) % 3;
        SaveSetting(L"CutsceneCamera", g_cutsceneCamera.load());
        break;
    case kItemPicture:
        XrPictureSet(XrPictureGet() + (step < 0 ? 2 : 1));
        SaveSetting(L"Picture", XrPictureGet());
        break;
    case kItemHeat:
        g_heatEffect = g_heatEffect.load() ? 0 : 1;
        SaveSetting(L"HeatDistortion", g_heatEffect.load());
        Log("HEAT distortion effect %s", g_heatEffect.load() ? "on, as the game draws it" : "off");
        break;
    case kItemLockFocus:
        g_lockFocus = !g_lockFocus.load();
        SaveSetting(L"LockFocus", g_lockFocus.load() ? 1 : 0);
        Log("FOCUS Lock focus %s (menu)", g_lockFocus.load() ? "On" : "Off");
        break;
    case kItemLockMouse:
        g_lockMouse = !g_lockMouse.load();
        SaveSetting(L"LockMouse", g_lockMouse.load() ? 1 : 0);
        Log("MOUSE Lock mouse %s (menu)", g_lockMouse.load() ? "On" : "Off");
        break;
    case kItemBlockWin:
        g_blockWinKey = !g_blockWinKey.load();
        SaveSetting(L"BlockWinKey", g_blockWinKey.load() ? 1 : 0);
        Log("WINKEY Block Windows key %s (menu)", g_blockWinKey.load() ? "On" : "Off");
        break;
    case kItemMenuSound:
        g_menuSound = (g_menuSound.load() + (step < 0 ? 3 : 1)) % 4;
        SaveSetting(L"MenuSound", g_menuSound.load());
        break;
    case kItemSnapshot:
        if (dir != 0) return;
        MenuSound(kSoundChange);
        CreateThread(nullptr, 0, SnapshotThread, nullptr, 0, nullptr);
        MenuClose();
        return;
    case kItemFgPacing:
        g_fgDirector = !g_fgDirector;
        if (!g_fgDirector) SaveSetting(L"FrameGenDirector", 0);
        OfxrPacingUpdate();
        break;
    case kItemFrameHandoff:
        g_frameHandoffXr = !g_frameHandoffXr.load();
        XrSetEndOnWorker(g_frameHandoffXr.load());
        SaveSetting(L"FrameHandoffXr", g_frameHandoffXr.load() ? 1 : 0);
        break;
    }
    MenuSound(kSoundChange);
    Log("MENU tab %d row %d item %d dir %d: scale %.2f pitch decoupled %d hud %.2f", g_menuTab, g_menuRow, static_cast<int>(item), dir, g_worldScale.load(), g_levelCamera.load(), g_hudDistanceSetting);
    MenuDraw();
}

// ---- snapshot: what the mod has in hand, for showing a problem from the headset. Two seconds to close the menu. ----
static std::atomic<int> g_snapNumber{0};
static bool BmpToJpeg(const std::wstring& bmp, const std::wstring& jpg) {
    IWICImagingFactory* f = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    bool ok = false;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* out = nullptr;
    IPropertyBag2* props = nullptr;
    if (SUCCEEDED(f->CreateDecoderFromFilename(bmp.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) && SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(f->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(jpg.c_str(), GENERIC_WRITE)) && SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) && SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&out, &props)) && SUCCEEDED(out->Initialize(props))) {
        UINT w = 0, h = 0;
        frame->GetSize(&w, &h);
        WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
        out->SetSize(w, h);
        out->SetPixelFormat(&fmt);
        ok = SUCCEEDED(out->WriteSource(frame, nullptr)) && SUCCEEDED(out->Commit()) && SUCCEEDED(enc->Commit());
    }
    for (IUnknown* u : std::initializer_list<IUnknown*>{props, out, enc, stream, frame, dec, f}) {
        if (u) u->Release();
    }
    return ok;
}
static uint8_t* UiTexture(int i, int* w, int* h);
static void* TextureResource(uint8_t* tex, uint32_t* state);
static DWORD WINAPI SnapshotThread(void*) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Sleep(2000);
    const int n = g_snapNumber.fetch_add(1) + 1;
    const std::wstring dir = g_dir + L"vrlab_snaps\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t stamp[32];
    swprintf_s(stamp, L"%02d%02d%02d_%d", t.wHour, t.wMinute, t.wSecond, n);
    std::vector<void*> res;
    std::vector<uint32_t> states;
    std::vector<std::wstring> bases;
    {
        std::lock_guard<std::mutex> l(g_eyesLock);
        int e = 0;
        for (uint8_t* eye : g_eyes) {
            if (void* r = EyeTexture(eye)) {
                res.push_back(r);
                states.push_back(*reinterpret_cast<uint32_t*>(EyeRecord(eye) + 0x28));
                bases.push_back(std::wstring(stamp) + (e == 0 ? L"_left" : L"_right"));
            }
            ++e;
        }
    }
    for (int i : {5, 0, 1, 2, 3, 4}) {
        int w = 0, h = 0;
        uint8_t* tex = UiTexture(i, &w, &h);
        uint32_t st = 0;
        void* r = tex ? TextureResource(tex, &st) : nullptr;
        if (r) {
            res.push_back(r);
            states.push_back(st);
            bases.push_back(std::wstring(stamp) + (i == 5 ? L"_hud" : L"_ui" + std::to_wstring(i)));
        }
    }
    std::vector<std::wstring> paths;
    std::vector<const wchar_t*> ptrs;
    for (auto& b : bases) paths.push_back(dir + b + L".bmp");
    for (auto& p : paths) ptrs.push_back(p.c_str());
    const bool queued = !res.empty() && CaptureRequest(res.data(), states.data(), ptrs.data(), static_cast<int>(res.size()));
    char state[256] = "";
    if (uint8_t* v = ActiveView()) {
        const float* c = reinterpret_cast<const float*>(v);
        const float* proj = MainLens(v);
        sprintf_s(state, "cam %.2f %.2f %.2f fwd %.3f %.3f %.3f lens %.2f vendor %d paused %d pitch %d", c[12], c[13], c[14], c[8], c[9], c[10], proj[5] != 0 ? 2.0 * atan(1.0 / fabs(proj[5])) * 57.29577951 : 0.0, g_vendorNow.load() ? 1 : 0, *reinterpret_cast<int*>(g_base + kPausedFlag), g_levelCamera.load());
    }
    Log("SNAP %d queued %d: %s %s", n, static_cast<int>(res.size()), queued ? "yes" : "no", state);
    // Written by the capture code as files appear. Each becomes a JPEG, listed in the index the lab reads.
    FILE* index = nullptr;
    for (size_t i = 0; i < paths.size(); ++i) {
        for (int w = 0; w < 200 && GetFileAttributesW(paths[i].c_str()) == INVALID_FILE_ATTRIBUTES; ++w) Sleep(100);
        Sleep(400);
        const std::wstring jpg = dir + bases[i] + L".jpg";
        if (BmpToJpeg(paths[i], jpg)) {
            DeleteFileW(paths[i].c_str());
            if (_wfopen_s(&index, (dir + L"index.txt").c_str(), L"a") == 0 && index) {
                fwprintf(index, L"%ls.jpg\n", bases[i].c_str());
                fclose(index);
            }
        }
    }
    Log("SNAP %d done", n);
    CoUninitialize();
    return 0;
}

// The game must not see the pad while the menu is open.
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, void*);
static XInputGetStateFn g_origXInput14, g_origXInput13, g_origXInput910, g_origXInputEx14, g_origXInputEx13;
static std::atomic<uint32_t> g_xinputCalls[5];
template <XInputGetStateFn* Orig, int Slot>
static DWORD WINAPI HookXInput(DWORD pad, void* state) {
    ++g_xinputCalls[Slot];
    const DWORD r = (*Orig)(pad, state);
    if (r == 0 && PadBlocked()) {
        const DWORD packet = *static_cast<DWORD*>(state);
        memset(state, 0, 16);
        *static_cast<DWORD*>(state) = packet;
    }
    return r;
}

static void InstallKeyHooks() {
    void* f = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetRawInputData"));
    const MH_STATUS a = f ? MH_CreateHook(f, reinterpret_cast<void*>(&HookRawData), reinterpret_cast<void**>(&g_origRawData)) : MH_ERROR_FUNCTION_NOT_FOUND;
    const MH_STATUS b = f ? MH_EnableHook(f) : MH_ERROR_FUNCTION_NOT_FOUND;
    Log("KEYS menu key %#x, raw input hook %s %s", g_menuKey.load(), MH_StatusToString(a), MH_StatusToString(b));
}
static void InstallPadHooks() {
    InstallKeyHooks();
    InstallDualSense();
    struct Item {
        const wchar_t* dll;
        const char* name;
        void* hook;
        void** orig;
    };
    // Ordinal 100 is XInputGetStateEx, which many games use for the guide button.
    const Item items[] = {
        {L"xinput1_4.dll", "XInputGetState", reinterpret_cast<void*>(&HookXInput<&g_origXInput14, 0>), reinterpret_cast<void**>(&g_origXInput14)},
        {L"xinput1_3.dll", "XInputGetState", reinterpret_cast<void*>(&HookXInput<&g_origXInput13, 1>), reinterpret_cast<void**>(&g_origXInput13)},
        {L"xinput9_1_0.dll", "XInputGetState", reinterpret_cast<void*>(&HookXInput<&g_origXInput910, 2>), reinterpret_cast<void**>(&g_origXInput910)},
        {L"xinput1_4.dll", MAKEINTRESOURCEA(100), reinterpret_cast<void*>(&HookXInput<&g_origXInputEx14, 3>), reinterpret_cast<void**>(&g_origXInputEx14)},
        {L"xinput1_3.dll", MAKEINTRESOURCEA(100), reinterpret_cast<void*>(&HookXInput<&g_origXInputEx13, 4>), reinterpret_cast<void**>(&g_origXInputEx13)},
    };
    for (const Item& h : items) {
        HMODULE m = LoadLibraryW(h.dll);
        void* f = m ? reinterpret_cast<void*>(GetProcAddress(m, h.name)) : nullptr;
        if (!f) continue;
        const MH_STATUS st = MH_CreateHook(f, h.hook, h.orig);
        const MH_STATUS en = MH_EnableHook(f);
        Log("PAD hook %ls %s %s", h.dll, MH_StatusToString(st), MH_StatusToString(en));
    }
}

// The game's real pad path is Windows.Gaming.Input, found by its log and by 0x16f9a3e. Both interfaces are hooked at
// their code, reached through a controller of our own asking. Vtable slots: IGamepad +0x40, IRawGameController +0x68.
struct GamepadReading {
    uint64_t timestamp;
    uint32_t buttons;
    uint32_t pad;
    double lt, rt, lx, ly, rx, ry;
};
using WgiGamepadReadFn = HRESULT(STDMETHODCALLTYPE*)(void*, GamepadReading*);
using WgiRawReadFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32, uint8_t*, UINT32, int*, UINT32, double*, uint64_t*);
static WgiGamepadReadFn g_origWgiGamepad;
static WgiRawReadFn g_origWgiRaw;
static std::atomic<uint32_t> g_wgiGamepadCalls{0}, g_wgiRawCalls{0}, g_wgiBlocked{0};
static HRESULT STDMETHODCALLTYPE HookWgiGamepad(void* self, GamepadReading* out) {
    const HRESULT r = g_origWgiGamepad(self, out);
    ++g_wgiGamepadCalls;
    if (SUCCEEDED(r) && out && PadBlocked()) {
        out->buttons = 0;
        out->lt = out->rt = out->lx = out->ly = out->rx = out->ry = 0;
        ++g_wgiBlocked;
    }
    return r;
}
static HRESULT STDMETHODCALLTYPE HookWgiRaw(void* self, UINT32 nb, uint8_t* b, UINT32 ns, int* sw, UINT32 na, double* a, uint64_t* t) {
    const HRESULT r = g_origWgiRaw(self, nb, b, ns, sw, na, a, t);
    ++g_wgiRawCalls;
    // Rest values differ by controller, so axes hold what they read before the menu opened.
    static double lastAxes[16];
    if (SUCCEEDED(r)) {
        if (PadBlocked()) {
            if (b) memset(b, 0, nb);
            if (sw) memset(sw, 0, ns * sizeof(int));
            if (a) memcpy(a, lastAxes, std::min<UINT32>(na, 16) * sizeof(double));
        } else if (a) {
            memcpy(lastAxes, a, std::min<UINT32>(na, 16) * sizeof(double));
        }
    }
    return r;
}
struct ComLike {
    void** vt;
};
static void InstallWgiHooks() {
    static bool gamepadDone = false, rawDone = false, failed = false;
    if ((gamepadDone && rawDone) || failed) return;
    HMODULE combase = LoadLibraryW(L"combase.dll");
    using RoInitFn = HRESULT(WINAPI*)(int);
    using RoGetFactoryFn = HRESULT(WINAPI*)(void*, const GUID&, void**);
    using MakeStringFn = HRESULT(WINAPI*)(const wchar_t*, UINT32, void**);
    auto roInit = combase ? reinterpret_cast<RoInitFn>(GetProcAddress(combase, "RoInitialize")) : nullptr;
    auto roFactory = combase ? reinterpret_cast<RoGetFactoryFn>(GetProcAddress(combase, "RoGetActivationFactory")) : nullptr;
    auto makeString = combase ? reinterpret_cast<MakeStringFn>(GetProcAddress(combase, "WindowsCreateString")) : nullptr;
    if (!roInit || !roFactory || !makeString) {
        failed = true;
        Log("WGI combase functions missing");
        return;
    }
    static bool inited = false;
    if (!inited) {
        roInit(1);  // multithreaded; a thread of this mod only
        inited = true;
    }
    // get_Gamepads and get_RawGameControllers are both slot 10 of their statics; a vector view's GetAt is 6, Size 7.
    auto firstOf = [&](const wchar_t* cls, const GUID& iid, const GUID* elementIid) -> ComLike* {
        void* name = nullptr;
        if (FAILED(makeString(cls, static_cast<UINT32>(wcslen(cls)), &name))) return nullptr;
        ComLike* statics = nullptr;
        if (FAILED(roFactory(name, iid, reinterpret_cast<void**>(&statics))) || !statics) return nullptr;
        ComLike* vec = nullptr;
        using GetVecFn = HRESULT(STDMETHODCALLTYPE*)(void*, ComLike**);
        if (FAILED(reinterpret_cast<GetVecFn>(statics->vt[10])(statics, &vec)) || !vec) return nullptr;
        UINT32 n = 0;
        using SizeFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32*);
        reinterpret_cast<SizeFn>(vec->vt[7])(vec, &n);
        if (!n) return nullptr;
        ComLike* item = nullptr;
        using GetAtFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT32, ComLike**);
        if (FAILED(reinterpret_cast<GetAtFn>(vec->vt[6])(vec, 0, &item))) return nullptr;
        (void)elementIid;
        return item;
    };
    static const GUID kGamepadStatics{0x8BBCE529, 0xD49C, 0x39E9, {0x95, 0x60, 0xE4, 0x7D, 0xDE, 0x96, 0xB7, 0xC8}};
    static const GUID kRawStatics{0xEB8D0792, 0xE95A, 0x4B19, {0xAF, 0xC7, 0x0A, 0x59, 0xF8, 0xBF, 0x75, 0x9E}};
    if (!gamepadDone) {
        if (ComLike* pad = firstOf(L"Windows.Gaming.Input.Gamepad", kGamepadStatics, nullptr)) {
            void* f = pad->vt[8];
            const MH_STATUS a = MH_CreateHook(f, reinterpret_cast<void*>(&HookWgiGamepad), reinterpret_cast<void**>(&g_origWgiGamepad));
            const MH_STATUS b = MH_EnableHook(f);
            Log("WGI gamepad hook %s %s", MH_StatusToString(a), MH_StatusToString(b));
            gamepadDone = true;
        }
    }
    if (!rawDone) {
        if (ComLike* raw = firstOf(L"Windows.Gaming.Input.RawGameController", kRawStatics, nullptr)) {
            void* f = raw->vt[13];
            const MH_STATUS a = MH_CreateHook(f, reinterpret_cast<void*>(&HookWgiRaw), reinterpret_cast<void**>(&g_origWgiRaw));
            const MH_STATUS b = MH_EnableHook(f);
            Log("WGI raw hook %s %s", MH_StatusToString(a), MH_StatusToString(b));
            rawDone = true;
        }
    }
}

// Runs every 16 ms: reads the pad underneath the hooks above.
// Keys count only while the game's own window is really in front (the focus fix makes the game believe it always is).
static bool KeyboardInFront() {
    HWND f = g_origGetForeground ? g_origGetForeground() : GetForegroundWindow();
    DWORD pid = 0;
    if (f) GetWindowThreadProcessId(f, &pid);
    return pid == GetCurrentProcessId();
}
static void PollPad() {
    XInputGetStateFn get = g_origXInput14 ? g_origXInput14 : g_origXInput13 ? g_origXInput13 : g_origXInput910;
    if (!get || !g_xrSession) return;
    const bool front = KeyboardInFront();
    const auto key = [front](int vk) { return front && (GetAsyncKeyState(vk) & 0x8000) != 0; };
    struct {
        DWORD packet;
        WORD buttons;
        uint8_t lt, rt;
        short lx, ly, rx, ry;
    } st{};
    WORD buttons = 0;
    short ly = 0, lx = 0;
    uint8_t lt = 0, rt = 0;
    for (DWORD pad = 0; pad < 4; ++pad) {
        if (get(pad, &st) == 0) {
            buttons |= st.buttons;
            lt = std::max(lt, st.lt);
            rt = std::max(rt, st.rt);
            if (abs(st.ly) > abs(ly)) ly = st.ly;
            if (abs(st.lx) > abs(lx)) lx = st.lx;
            if (st.lt > 40 || st.rt > 40) g_lastTrigger = GetTickCount64();
        }
    }
    {
        // DualSense, read by the mod itself (dualsense.inc). It counts as a pad; the menu shows PlayStation names while it is used.
        const WORD xbox = buttons;
        DsState ds{};
        if (DsRead(&ds)) {
            buttons |= ds.buttons;
            lt = std::max(lt, ds.lt);
            rt = std::max(rt, ds.rt);
            if (abs(ds.ly) > abs(ly)) ly = ds.ly;
            if (abs(ds.lx) > abs(lx)) lx = ds.lx;
            if (ds.lt > 40 || ds.rt > 40) g_lastTrigger = GetTickCount64();
            if (ds.buttons && !xbox) g_menuDs = true;
        }
        if (xbox) g_menuDs = false;
    }
    const ULONGLONG now = GetTickCount64();
    // Keyboard: the menu key opens and closes, on the press only (key repeat ignored).
    {
        static bool keyWas = false;
        const bool keyNow = key(g_menuKey.load());
        const bool navKeys = key(VK_UP) || key(VK_DOWN) || key(VK_LEFT) || key(VK_RIGHT) || key(VK_RETURN) || key(VK_ESCAPE) || key(VK_BACK) ||
                             key(VK_PRIOR) || key(VK_NEXT) || key('Q') || key('E') || keyNow;
        if (g_keysSwallow && !g_menuOpen && !navKeys) g_keysSwallow = false;
        if (keyNow && !keyWas) {
            keyWas = true;
            g_menuKeys = true;
            if (g_menuOpen) {
                MenuClose();
                g_keysSwallow = true;
            } else {
                MenuOpen();
            }
            Log("MENU %s by keyboard", g_menuOpen.load() ? "opened" : "closed");
            return;
        }
        keyWas = keyNow;
    }
    // Both sticks clicked and held: open or close.
    static ULONGLONG since = 0;
    static bool fired = false;
    const bool held = (buttons & 0x00C0) == 0x00C0;
    if (!held) {
        since = 0;
        fired = false;
    } else if (!since) {
        since = now;
    } else if (!fired && now - since >= 500) {
        fired = true;
        if (g_menuOpen) MenuClose();
        else MenuOpen();
        return;
    }
    if (g_padSwallow && !g_menuOpen && buttons == 0 && lt < 30 && rt < 30 && abs(lx) < 8000 && abs(ly) < 8000) g_padSwallow = false;
    if (!g_menuOpen) return;
    // One step per press, then repeating after a short hold, so key repeat never skips rows.
    enum { kUp, kDown, kLeft, kRight, kA, kB, kTabLeft, kTabRight, kCount };
    const bool padDown[kCount] = {(buttons & 1) != 0 || ly > 16000, (buttons & 2) != 0 || ly < -16000, (buttons & 4) != 0 || lx < -16000, (buttons & 8) != 0 || lx > 16000, (buttons & 0x1000) != 0, (buttons & 0x2000) != 0,
                                   (buttons & 0x0100) != 0 || lt > 120, (buttons & 0x0200) != 0 || rt > 120};
    const bool keyDown[kCount] = {key(VK_UP), key(VK_DOWN), key(VK_LEFT), key(VK_RIGHT), key(VK_RETURN), key(VK_ESCAPE) || key(VK_BACK), key(VK_PRIOR) || key('Q'), key(VK_NEXT) || key('E')};
    bool now_down[kCount];
    for (int i = 0; i < kCount; ++i) {
        now_down[i] = padDown[i] || keyDown[i];
        if (padDown[i] && !g_menuKeys.load()) continue;
        if (padDown[i]) g_menuKeys = false;
        else if (keyDown[i]) g_menuKeys = true;
    }
    static ULONGLONG next[kCount] = {};
    static bool was[kCount] = {};
    for (int i = 0; i < kCount; ++i) {
        bool press = false;
        if (now_down[i] && !was[i]) {
            press = true;
            next[i] = now + 400;
        } else if (now_down[i] && i <= kRight && now >= next[i]) {
            press = true;
            next[i] = now + 150;
        }
        was[i] = now_down[i];
        if (!press) continue;
        if (i == kUp || i == kDown) {
            MenuRowStep(i == kUp ? -1 : 1);
        } else if (i == kLeft || i == kRight) {
            MenuChange(i == kLeft ? -1 : 1);
        } else if (i == kA) {
            MenuChange(0);
        } else if (i == kTabLeft || i == kTabRight) {
            MenuTabStep(i == kTabLeft ? -1 : 1);
        } else {
            MenuClose();
            if (keyDown[kB]) g_keysSwallow = true;
        }
        if (!g_menuOpen) return;
    }
}

static DWORD WINAPI PadThread(void*) {
    g_padThreadId = GetCurrentThreadId();
    ULONGLONG lastTry = 0;
    for (;;) {
        Sleep(16);
        FocusTick();
        PollPad();
        const ULONGLONG now = GetTickCount64();
        {
            static ULONGLONG lastDs = 0;
            static int dsLines = 0;
            if (g_dsGameHandles.load() && now - lastDs > 10000 && dsLines < 60) {
                lastDs = now;
                ++dsLines;
                Log("DUALSENSE game reads %u (overlapped %u), blanked while the menu was open %u", g_dsGameReads.load(), g_dsGamePending.load(), g_dsGameBlanked.load());
            }
        }
        if (now - lastTry > 2000) {
            lastTry = now;
            InstallWgiHooks();
        }
    }
}

// ---- DLSS for each eye: one Streamline viewport per view. Main 0, left eye 1, right eye 2. ----
// The game has one viewport and rebuilds DLSS when the output size changes, and it skips offscreen views. So on the
// render thread: the upscale pass sees eyes as ordinary views, and each eye calls the DLSS step directly on its own viewport.
static std::atomic<bool> g_eyeDlss{true};
static std::atomic<int> g_slViewport{0};
static std::atomic<int> g_slLogLeft{12};
static std::atomic<uint32_t> g_slCount[8];
static const size_t kViewportValue = 0x20;  // sl::ViewportHandle: next, GUID, version, then the value. Seen live, always 0 from the game.
struct ViewportCopy {
    uint8_t bytes[0x30];
    explicit ViewportCopy(const void* from) {
        memcpy(bytes, from, sizeof(bytes));
        *reinterpret_cast<uint32_t*>(bytes + kViewportValue) = static_cast<uint32_t>(g_slViewport.load());
    }
};
using SlEvaluateFn = int(__cdecl*)(uint32_t, const void*, const void**, uint32_t, void*);
using SlSetConstFn = int(__cdecl*)(const void*, const void*, const void*);
using SlGetFeatureFn = int(__cdecl*)(uint32_t, const char*, void**);
using SlSetOptionsFn = int(__cdecl*)(const void*, const void*);
static SlEvaluateFn g_origSlEvaluate;
static SlSetConstFn g_origSlSetConst;
static SlGetFeatureFn g_origSlGetFeature;
static SlSetOptionsFn g_origSlSetOptions;
// ---- GPU time of each DLSS call, by timestamps either side of it on the game's own command list. Lab probe. ----
static const UINT kDlssSlots = 3, kDlssRing = 16;
static ID3D12QueryHeap* g_dlssHeap;
static ID3D12Resource* g_dlssRead;
static UINT64 g_dlssFreq;
static std::atomic<uint32_t> g_dlssFrame[kDlssSlots];
static std::atomic<uint64_t> g_dlssTicks[kDlssSlots], g_dlssCount[kDlssSlots];
static std::atomic<uint64_t> g_eyeSpanTicks{0}, g_eyeSpanCount{0};
static std::atomic<uint64_t> g_splitBetweenTicks{0}, g_splitBetweenCount{0}, g_rightEndCount{0};
static UINT64 g_rightEnds[32];
static bool DlssTimerBegin(ID3D12GraphicsCommandList* list, int vp, UINT* index) {
    if (!g_labProbes.load() || vp < 0 || vp >= static_cast<int>(kDlssSlots) || !list) return false;
    if (!g_dlssHeap) {
        ID3D12Device* dev = nullptr;
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&dev)))) return false;
        D3D12_QUERY_HEAP_DESC qd{};
        qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qd.Count = kDlssSlots * kDlssRing * 2;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = qd.Count * 8;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        auto* q = static_cast<ID3D12CommandQueue*>(CaptureQueue());
        const bool ok = q && SUCCEEDED(q->GetTimestampFrequency(&g_dlssFreq)) && SUCCEEDED(dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&g_dlssHeap))) && SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_dlssRead)));
        dev->Release();
        if (!ok) return false;
    }
    const uint32_t f = g_dlssFrame[vp].fetch_add(1);
    *index = (vp * kDlssRing + f % kDlssRing) * 2;
    // What an earlier use of this slot measured has finished by now: the ring is many frames long.
    if (f >= kDlssRing) {
        const UINT old = *index;
        D3D12_RANGE range{old * 8, (old + 2) * 8};
        UINT64* m = nullptr;
        if (SUCCEEDED(g_dlssRead->Map(0, &range, reinterpret_cast<void**>(&m)))) {
            const UINT64 a = m[old], b = m[old + 1];
            D3D12_RANGE none{0, 0};
            g_dlssRead->Unmap(0, &none);
            if (b > a) {
                g_dlssTicks[vp] += b - a;
                ++g_dlssCount[vp];
                static UINT64 leftEnd = 0;
                // Split of an eye. Left's DLSS end to right's DLSS start: left's work after DLSS plus right's scene.
                // Right's DLSS end to the mod's copies: right's work after DLSS, at output size.
                if (vp == 2) {
                    if (leftEnd && a > leftEnd) {
                        g_splitBetweenTicks += a - leftEnd;
                        ++g_splitBetweenCount;
                    }
                    g_rightEnds[g_rightEndCount.fetch_add(1) % 32] = b;
                }
                if (vp == 1) leftEnd = b;
                if (vp == 2 && leftEnd && b > leftEnd) {
                    g_eyeSpanTicks += b - leftEnd;
                    ++g_eyeSpanCount;
                    leftEnd = 0;
                }
            }
        }
    }
    list->EndQuery(g_dlssHeap, D3D12_QUERY_TYPE_TIMESTAMP, *index);
    return true;
}
static void DlssTimerEnd(ID3D12GraphicsCommandList* list, UINT index) {
    list->EndQuery(g_dlssHeap, D3D12_QUERY_TYPE_TIMESTAMP, index + 1);
    list->ResolveQueryData(g_dlssHeap, D3D12_QUERY_TYPE_TIMESTAMP, index, 2, g_dlssRead, static_cast<UINT64>(index) * 8);
}
// ---- Streamline's resource tags: where each eye's depth and motion vectors are. Layout from sl_core_types.h. ----
struct SlBase {
    void* next;
    uint8_t type[16];
    size_t version;
};
struct SlResource : SlBase {
    uint32_t kind;
    void* native;
    void* memory;
    void* view;
    uint32_t state, width, height, nativeFormat;
};
struct SlExtent {
    uint32_t top, left, width, height;
};
struct SlTag : SlBase {
    SlResource* resource;
    uint32_t bufferType;
    uint32_t lifecycle;
    SlExtent extent;
};
static std::atomic<int> g_slEvalLogLeft{0};
static int __cdecl HookSlEvaluate(uint32_t feature, const void* frame, const void** inputs, uint32_t n, void* cmd) {
    ++g_slCount[0];
    const int vp = g_slViewport.load();
    if (g_slEvalLogLeft.load() > 0 && g_slEvalLogLeft.fetch_sub(1) > 0) {
        for (uint32_t i = 0; i < n; ++i) {
            const SlBase* b = static_cast<const SlBase*>(inputs[i]);
            uint32_t g = 0;
            memcpy(&g, b->type, 4);
            Log("SLEVAL viewport %d feature %u input %u/%u guid %08x version %zu", vp, feature, i, n, g, b->version);
            if (g == 0x4c6a5aad) {
                const SlTag* t = reinterpret_cast<const SlTag*>(b);
                D3D12_RESOURCE_DESC d{};
                if (t->resource && t->resource->native) d = static_cast<ID3D12Resource*>(t->resource->native)->GetDesc();
                Log("SLEVAL  tag type %u native %p state %#x lifecycle %u extent %u %u %ux%u, resource %llux%u format %u flags %#x", t->bufferType, t->resource ? t->resource->native : nullptr, t->resource ? t->resource->state : 0, t->lifecycle, t->extent.left, t->extent.top, t->extent.width, t->extent.height, static_cast<unsigned long long>(d.Width), d.Height, static_cast<unsigned>(d.Format), static_cast<unsigned>(d.Flags));
            }
        }
    }
    auto* timed = static_cast<ID3D12GraphicsCommandList*>(cmd);
    UINT timerIndex = 0;
    const bool timing = feature == 0 && DlssTimerBegin(timed, vp, &timerIndex);
    struct End {
        bool on;
        ID3D12GraphicsCommandList* l;
        UINT i;
        ~End() {
            if (on) DlssTimerEnd(l, i);
        }
    } end{timing, timed, timerIndex};
    int mvIndex = -1;
    const SlTag* depthTag = nullptr, *mvTag = nullptr;
    if ((vp == 1 || vp == 2) && feature == 0) {
        for (uint32_t i = 0; i < n; ++i) {
            const SlBase* b = static_cast<const SlBase*>(inputs[i]);
            uint32_t g = 0;
            memcpy(&g, b->type, 4);
            if (g == 0x4c6a5aad) {
                const SlTag* t = reinterpret_cast<const SlTag*>(b);
                if (t->bufferType == 0 && t->resource) {
                    // Lab check: each eye has its own depth buffer, so a buffer seen under both viewport numbers means the
                    // number was wrong for one of those calls (set on one thread, read on another).
                    static std::mutex vpm;
                    static std::map<void*, std::array<uint64_t, 3>> seen;
                    static uint64_t calls = 0;
                    std::lock_guard<std::mutex> l(vpm);
                    ++seen[t->resource->native][vp];
                    if (++calls % 2000 == 0 && g_labProbes.load()) {
                        for (const auto& kv : seen) Log("DLSS depth %p under viewport 1: %llu, 2: %llu (thread %lu)", kv.first, kv.second[1], kv.second[2], GetCurrentThreadId());
                    }
                    XrRebuildCopyDepth(vp - 1, cmd, t->resource->native);
                }
                if (t->bufferType == 0 && t->resource) depthTag = t;
                if (t->bufferType == 1 && t->resource) {
                    XrRebuildCopyMotion(vp - 1, cmd, t->resource->native, t->resource->state);
                    mvTag = t;
                    mvIndex = static_cast<int>(i);
                }
            }
        }
    }
    if (vp == 0 || feature != 0 || n == 0 || n > 8) return g_origSlEvaluate(feature, frame, inputs, n, cmd);
    const void* local[8];
    memcpy(local, inputs, n * sizeof(void*));
    ViewportCopy copy(inputs[0]);
    local[0] = copy.bytes;
    // 1.06: in alternate eye, DLSS gets motion vectors with the objects' own movement scaled to the eye's history age.
    alignas(16) uint8_t tagCopy[sizeof(SlTag) + 16], resCopy[sizeof(SlResource) + 16];
    if (mvTag && depthTag && mvIndex > 0 && MvFixMode() != 0) {
        if (void* fixed = MvFixRun(vp, cmd, depthTag->resource->native, mvTag->resource->native, mvTag->resource->state, g_alternateNow.load())) {
            memcpy(resCopy, mvTag->resource, sizeof(SlResource));
            memcpy(tagCopy, mvTag, sizeof(SlTag));
            auto* rc = reinterpret_cast<SlResource*>(resCopy);
            rc->native = fixed;
            rc->state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            reinterpret_cast<SlTag*>(tagCopy)->resource = rc;
            local[mvIndex] = tagCopy;
        }
    }
    const int r = g_origSlEvaluate(feature, frame, local, n, cmd);
    ++g_slCount[3];
    if (r != 0 && g_slLogLeft.fetch_sub(1) > 0) Log("SL evaluate viewport %d result %d", vp, r);
    return r;
}
struct EyeTagged {
    std::atomic<ID3D12Resource*> resource{nullptr};
    std::atomic<uint32_t> state{0};
    SlExtent extent{};
};
static EyeTagged g_eyeDepthTag[3], g_eyeMotionTag[3];
using SlSetTagFn = int(__cdecl*)(const void*, const SlTag*, uint32_t, void*);
static SlSetTagFn g_origSlSetTag;
static std::atomic<int> g_slTagLogLeft{0};
static int __cdecl HookSlSetTag(const void* viewport, const SlTag* tags, uint32_t n, void* cmd) {
    const int vp = g_slViewport.load();
    for (uint32_t i = 0; i < n && vp >= 0 && vp < 3; ++i) {
        const SlTag& t = tags[i];
        if (!t.resource) continue;
        EyeTagged* into = t.bufferType == 0 ? &g_eyeDepthTag[vp] : t.bufferType == 1 ? &g_eyeMotionTag[vp] : nullptr;
        if (into) {
            into->resource = static_cast<ID3D12Resource*>(t.resource->native);
            into->state = t.resource->state;
            into->extent = t.extent;
        }
        if (g_slTagLogLeft.load() > 0 && g_slTagLogLeft.fetch_sub(1) > 0) {
            D3D12_RESOURCE_DESC d{};
            if (t.resource->native) d = static_cast<ID3D12Resource*>(t.resource->native)->GetDesc();
            Log("SLTAG viewport %d type %u native %p state %#x lifecycle %u, sl size %ux%u format %u, extent %u %u %ux%u, resource %llux%u format %u flags %#x", vp, t.bufferType, t.resource->native, t.resource->state, t.lifecycle, t.resource->width, t.resource->height, t.resource->nativeFormat, t.extent.left, t.extent.top, t.extent.width, t.extent.height, static_cast<unsigned long long>(d.Width), d.Height, static_cast<unsigned>(d.Format), static_cast<unsigned>(d.Flags));
        }
    }
    if (g_slViewport.load() == 0 || !viewport) return g_origSlSetTag(viewport, tags, n, cmd);
    ViewportCopy copy(viewport);
    return g_origSlSetTag(copy.bytes, tags, n, cmd);
}
static std::atomic<int> g_slConstLogLeft{0};
static int __cdecl HookSlSetConst(const void* values, const void* frame, const void* viewport) {
    ++g_slCount[2];
    if (values && (g_slViewport.load() == 1 || g_slViewport.load() == 2)) {
        // The game's motion vector scale, for the alternate eye rebuild. After five 4x4 matrices: jitter, then mvec scale.
        const float* f = reinterpret_cast<const float*>(static_cast<const uint8_t*>(values) + sizeof(SlBase));
        const float* a = f + 80;
        XrRebuildMvScale(a[2], a[3]);
        // Matrices: cameraViewToClip, clipToCameraView, clipToLensClip, clipToPrevClip (+48), prevClipToClip.
        MvFixSetMatrix(g_slViewport.load(), f + 48, a[2], a[3]);
    }
    if (g_slConstLogLeft.load() > 0 && g_slConstLogLeft.fetch_sub(1) > 0 && values) {
        const float* f = reinterpret_cast<const float*>(static_cast<const uint8_t*>(values) + sizeof(SlBase));
        const uint32_t* u = reinterpret_cast<const uint32_t*>(f);
        // After five 4x4 matrices: jitter, mvec scale, pinhole, position, up, right, fwd, near, far, fov, aspect, invalid, booleans.
        const float* a = f + 80;
        Log("SLCONST viewport %d viewToClip %.4f %.4f %.4f %.4f / %.4f %.4f / %.4f %.4f %.4f %.4f", g_slViewport.load(), f[0], f[5], f[10], f[11], f[14], f[15], f[8], f[9], f[2], f[3]);
        Log("SLCONST jitter %.3f %.3f mvec scale %.5f %.5f pos %.3f %.3f %.3f near %.3f far %.1f fov %.3f aspect %.3f bools %u %u %u %u", a[0], a[1], a[2], a[3], a[6], a[7], a[8], a[18], a[19], a[20], a[21], u[80 + 23], u[80 + 24], u[80 + 25], u[80 + 26]);
    }
    if (g_slViewport.load() == 0) return g_origSlSetConst(values, frame, viewport);
    ViewportCopy copy(viewport);
    const int r = g_origSlSetConst(values, frame, copy.bytes);
    if (r != 0 && g_slLogLeft.fetch_sub(1) > 0) Log("SL constants viewport %d result %d", g_slViewport.load(), r);
    return r;
}
// DLSS preset (sl::DLSSOptions, Streamline 2.4 as the game ships it with DLSS 3.7.0): after the 32 byte base, mode at +32,
// output size, sharpness, exposure, three one-byte flags, then the presets as uint32 at +60 (DLAA), +64 (quality),
// +68 (balanced), +72 (performance), +76 (ultra performance). 0 is the DLL's default; 1 to 6 are A to F.
// DlssPreset in the ini (or lab "dlsspreset n") puts one preset in every mode for the eyes; 0 leaves the game's.
static std::atomic<int> g_dlssPreset{0};
static int __cdecl HookSlSetOptions(const void* viewport, const void* options) {
    ++g_slCount[4];
    if (options) {
        const uint8_t* o = static_cast<const uint8_t*>(options);
        static uint32_t lastMode = 0xffffffff, lastPerf = 0xffffffff;
        const uint32_t mode = *reinterpret_cast<const uint32_t*>(o + 32), perf = *reinterpret_cast<const uint32_t*>(o + 72);
        if (mode != lastMode || perf != lastPerf) {
            lastMode = mode;
            lastPerf = perf;
            const uint32_t* pr = reinterpret_cast<const uint32_t*>(o + 60);
            Log("DLSS options viewport %d: mode %u, output %ux%u, presets DLAA %u quality %u balanced %u performance %u ultra performance %u, forced %d",
                g_slViewport.load(), mode, *reinterpret_cast<const uint32_t*>(o + 36), *reinterpret_cast<const uint32_t*>(o + 40), pr[0], pr[1], pr[2], pr[3], pr[4], g_dlssPreset.load());
        }
    }
    const int preset = g_dlssPreset.load();
    alignas(8) uint8_t local[128];
    if (preset > 0 && options && g_slViewport.load() != 0) {
        memcpy(local, options, 88);
        for (int i = 0; i < 5; ++i) reinterpret_cast<uint32_t*>(local + 60)[i] = static_cast<uint32_t>(preset);
        options = local;
    }
    if (g_slViewport.load() == 0) return g_origSlSetOptions(viewport, options);
    ViewportCopy copy(viewport);
    const int r = g_origSlSetOptions(copy.bytes, options);
    if (r != 0 && g_slLogLeft.fetch_sub(1) > 0) Log("SL options viewport %d result %d", g_slViewport.load(), r);
    return r;
}
static int __cdecl HookSlGetFeature(uint32_t feature, const char* name, void** fn) {
    const int r = g_origSlGetFeature(feature, name, fn);
    if (r == 0 && fn && *fn && name && !strcmp(name, "slDLSSSetOptions") && !g_origSlSetOptions) {
        g_origSlSetOptions = reinterpret_cast<SlSetOptionsFn>(*fn);
        *fn = reinterpret_cast<void*>(&HookSlSetOptions);
        Log("SL options routed");
    }
    return r;
}

static int EyeIndexOfJob(uint8_t* job) {
    if (!job) return 0;
    uint8_t* owner = nullptr;
    if (!SafeCopy(&owner, job + 0x1ff8, 8) || !owner) return 0;
    if (owner == g_eyeA.load()) return 1;
    if (owner == g_eyeB.load()) return 2;
    return 0;
}
// The constants step takes the job's view and runs just before its DLSS, so it names the viewport for what follows.
using SlConstantsFn = void(__fastcall*)(uint8_t*, int, int, int);
static SlConstantsFn g_origSlConstants;
static void __fastcall HookSlConstants(uint8_t* job, int frame, int w, int h) {
    g_slViewport = g_eyeDlss ? EyeIndexOfJob(job) : 0;
    g_origSlConstants(job, frame, w, h);
}
using UpscalePassFn = void(__fastcall*)(uint8_t*, int);
static UpscalePassFn g_origUpscalePass;
static void __fastcall HookUpscalePass(uint8_t* list, int count) {
    int saved[8] = {};
    uint8_t* jobs[8] = {};
    const int n = std::min(count, 8);
    if (g_eyeDlss && count > 0) {
        for (int i = 0; i < n; ++i) {
            uint8_t** entry = *reinterpret_cast<uint8_t***>(list + 8 + i * 16);
            uint8_t* job = entry ? *entry : nullptr;
            if (EyeIndexOfJob(job)) {
                jobs[i] = job;
                int* id = reinterpret_cast<int*>(job + 0xf90);
                saved[i] = *id;
                *id = 0;  // negative is what makes the pass skip a view
            }
        }
    }
    g_origUpscalePass(list, count);
    for (int i = 0; i < n; ++i) {
        if (jobs[i]) *reinterpret_cast<int*>(jobs[i] + 0xf90) = saved[i];
    }
    g_slViewport = 0;
}
using UpEvalFn = void(__fastcall*)(uint8_t*, uint32_t*);
static UpEvalFn g_origUpEval;
static void __fastcall HookUpEval(uint8_t* self, uint32_t* desc) {
    const int vp = g_slViewport.load();
    if (vp == 0 || !g_eyeDlss) {
        g_origUpEval(self, desc);
        return;
    }
    static std::atomic<int> left{6};
    if (left.fetch_sub(1) > 0) Log("EYEDLSS viewport %d in %ux%u out %ux%u method %d ready %u", vp, desc[0], desc[1], desc[2], desc[3], *reinterpret_cast<int*>(self + 0x10), self[0xd]);
    // Only once the game's own DLSS is set up, and only for the DLSS method.
    if (*reinterpret_cast<int*>(self + 0x10) != 2 || !self[0xd]) return;
    reinterpret_cast<UpEvalFn>(g_base + kUpEvalDlss.rva)(self, desc);
}

static void InstallSlProbe() {
    HMODULE m = GetModuleHandleW(L"sl.interposer.dll");
    if (!m) m = LoadLibraryW((g_dir + L"sl.interposer.dll").c_str());
    if (!m) {
        Log("SL interposer not loaded");
        return;
    }
    struct Item {
        const char* name;
        void* hook;
        void** orig;
    };
    const Item items[] = {{"slEvaluateFeature", reinterpret_cast<void*>(&HookSlEvaluate), reinterpret_cast<void**>(&g_origSlEvaluate)},
                          {"slSetConstants", reinterpret_cast<void*>(&HookSlSetConst), reinterpret_cast<void**>(&g_origSlSetConst)},
                          {"slSetTag", reinterpret_cast<void*>(&HookSlSetTag), reinterpret_cast<void**>(&g_origSlSetTag)},
                          {"slGetFeatureFunction", reinterpret_cast<void*>(&HookSlGetFeature), reinterpret_cast<void**>(&g_origSlGetFeature)}};
    for (const Item& h : items) {
        void* f = reinterpret_cast<void*>(GetProcAddress(m, h.name));
        const MH_STATUS st = f ? MH_CreateHook(f, h.hook, h.orig) : MH_ERROR_FUNCTION_NOT_FOUND;
        const MH_STATUS en = f ? MH_EnableHook(f) : MH_UNKNOWN;
        Log("SL hook %s %s %s", h.name, MH_StatusToString(st), MH_StatusToString(en));
    }
    if (!Check(kUpscalePass) || !Check(kSlConstants) || !Check(kUpEval) || !Check(kUpEvalDlss)) {
        g_eyeDlss = false;
        return;
    }
    MH_CreateHook(g_base + kUpscalePass.rva, reinterpret_cast<void*>(&HookUpscalePass), reinterpret_cast<void**>(&g_origUpscalePass));
    MH_CreateHook(g_base + kSlConstants.rva, reinterpret_cast<void*>(&HookSlConstants), reinterpret_cast<void**>(&g_origSlConstants));
    MH_CreateHook(g_base + kUpEval.rva, reinterpret_cast<void*>(&HookUpEval), reinterpret_cast<void**>(&g_origUpEval));
    Log("EYEDLSS hooks %s", MH_StatusToString(MH_EnableHook(MH_ALL_HOOKS)));
}

// ---- the eyes need the game's own anti-aliasing, which it turns off when an upscaler is chosen ----
static std::atomic<bool> g_regForce{false};
static std::atomic<bool> g_skipLauncher{true};
static std::atomic<bool> g_smallFlat{true};
// The game's window in VR, 16 by 9: 2560x1440 when the main monitor has room, else 1920x1080, else 1280x720, so it never hangs
// off a smaller screen. FlatWindowHeight in the ini (1440, 1080 or 720) picks one by hand. The window also sets the HUD's
// resolution: 1440 gives the sharpest HUD.
static int g_flatW = 0, g_flatH = 0;
static void PickFlatWindow() {
    if (g_flatW) return;
    int want = static_cast<int>(GetPrivateProfileIntW(L"VR", L"FlatWindowHeight", 0, (g_dir + L"RiftApartVR.ini").c_str()));
    const int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    if (want != 1440 && want != 1080 && want != 720) want = sw >= 2560 && sh >= 1440 ? 1440 : sw >= 1920 && sh >= 1080 ? 1080 : 720;
    g_flatH = want;
    g_flatW = want * 16 / 9;
    Log("FLAT window %dx%d (main monitor %dx%d)", g_flatW, g_flatH, sw, sh);
}
// The game's own graphics settings the mod sets for VR: on a new install and from the Performance page's button
// (OptimizeGameSettings=1 in the ini means "at the next launch"). Written to the real registry before the game reads it,
// because the game saves its own values over the registry when it exits. Film grain and motion blur stay at 1, the value
// Steve's lowest settings saved. Names and values: RE_NOTES, "Game settings".
static std::atomic<bool> g_gameSettingsThisRun{false};  // also answered at the read, in case a first run writes its own first
static void ApplyVrGameSettings(const wchar_t* ini) {
    if (GetPrivateProfileIntW(L"VR", L"OptimizeGameSettings", 1, ini) == 0) return;
    HKEY key = nullptr;
    const LSTATUS open = RegCreateKeyExW(HKEY_CURRENT_USER, kGameGraphicsKey, 0, nullptr, 0, KEY_READ | KEY_SET_VALUE, nullptr, &key, nullptr);
    if (open != ERROR_SUCCESS) {
        Log("GAME SETTINGS could not open the registry key: %ld. Left for the next launch.", static_cast<long>(open));
        return;
    }
    int changed = 0;
    for (const VrGameSetting& s : kVrGameSettings) {
        DWORD old = 0, size = sizeof(old), type = 0;
        const bool had = RegQueryValueExW(key, s.name, nullptr, &type, reinterpret_cast<BYTE*>(&old), &size) == ERROR_SUCCESS;
        if (!had || old != s.value) {
            Log("GAME SETTINGS %ls %s%lu -> %lu", s.name, had ? "" : "unset ", had ? old : 0ul, s.value);
            ++changed;
        }
        RegSetValueExW(key, s.name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&s.value), sizeof(s.value));
    }
    RegCloseKey(key);
    g_gameSettingsThisRun = true;
    WritePrivateProfileStringW(L"VR", L"OptimizeGameSettings", L"0", ini);
    Log("GAME SETTINGS set for VR, %d changed", changed);
}
static void OverrideSetting(const wchar_t* name, void* data) {
    if (!name || !data) return;
    if (g_gameSettingsThisRun.load())
        for (const VrGameSetting& s : kVrGameSettings)
            if (!_wcsicmp(name, s.name)) {
                *static_cast<DWORD*>(data) = s.value;
                return;
            }
    {
        // Every DWORD setting the game reads, once, with the value it had: so a log shows the player's game settings.
        static std::mutex m;
        static std::set<std::wstring> seen;
        std::lock_guard<std::mutex> l(m);
        if (seen.size() < 200 && seen.insert(name).second) Log("GAMESET %ls %d", name, *static_cast<int*>(data));
    }
    // The game paces itself to VSync and its RefreshRate setting even when the flat window is not shown at that rate. In VR the
    // headset sets the pace, so the game is told VSync is off (RigB was held at 60 by this). GameVSyncOff=0 in the ini to keep it.
    if (!_wcsicmp(name, L"VSync") && GetPrivateProfileIntW(L"VR", L"GameVSyncOff", 1, (g_dir + L"RiftApartVR.ini").c_str()) != 0 &&
        static_cast<int>(GetPrivateProfileIntW(L"Force", L"VSync", -1, (g_dir + L"RiftApartVR.ini").c_str())) < 0) {
        if (*static_cast<int*>(data) != 0) Log("REG VSync was %d, the game is told 0", *static_cast<int*>(data));
        *static_cast<int*>(data) = 0;
        return;
    }
    // HDR output makes the back buffer 10 bit PQ, which the headset's flat screen cannot show (menus went black for a player,
    // 2026-11-12). The headset gets its own SDR picture anyway, so the game is told HDR is off. [Force] HDR=1 keeps it.
    if (!_wcsicmp(name, L"HDR") && static_cast<int>(GetPrivateProfileIntW(L"Force", L"HDR", -1, (g_dir + L"RiftApartVR.ini").c_str())) < 0) {
        if (*static_cast<int*>(data) != 0) Log("REG HDR was %d, the game is told 0", *static_cast<int*>(data));
        *static_cast<int*>(data) = 0;
        return;
    }
    if (g_skipLauncher && !_wcsicmp(name, L"ShowLauncher")) {
        Log("REG ShowLauncher was %d, the game is told 0", *static_cast<int*>(data));
        *static_cast<int*>(data) = 0;
        return;
    }
    {
        // [Force] section of the ini: any DWORD game setting, by its registry name, for tests and for the VR effects choice.
        const int forced = static_cast<int>(GetPrivateProfileIntW(L"Force", name, -1, (g_dir + L"RiftApartVR.ini").c_str()));
        if (forced >= 0) {
            if (*static_cast<int*>(data) != forced) Log("REG %ls was %d, forced %d", name, *static_cast<int*>(data), forced);
            *static_cast<int*>(data) = forced;
            return;
        }
    }
    if (g_smallFlat) {
        // The window sets the HUD's layout and the size of the game's own view, which only draws the HUD now.
        // 16 by 9 keeps HUD pieces in reach whatever the monitor. The monitor shows an eye.
        int small = -1;
        if (!_wcsicmp(name, L"Fullscreen") || !_wcsicmp(name, L"ExclusiveFullscreen") || !_wcsicmp(name, L"WindowMaximized")) small = 0;
        else if (!_wcsicmp(name, L"WindowWidth") || !_wcsicmp(name, L"UserWindowWidth")) small = (PickFlatWindow(), g_flatW);
        else if (!_wcsicmp(name, L"WindowHeight") || !_wcsicmp(name, L"UserWindowHeight")) small = (PickFlatWindow(), g_flatH);
        if (small >= 0) {
            if (*static_cast<int*>(data) != small) Log("REG %ls was %d, the game is told %d", name, *static_cast<int*>(data), small);
            *static_cast<int*>(data) = small;
            return;
        }
    }
    if (!g_regForce) return;
    int value = -1;
    if (!_wcsicmp(name, L"UpscaleMethod")) value = 0;
    else if (!_wcsicmp(name, L"AA")) value = 2;
    // Nobody sees the flat view in VR: a target it cannot meet keeps it small. Eyes are sized on their own (measured, build 29).
    else if (!_wcsicmp(name, L"DynamicResolutionTargetFPS")) value = 120;
    if (value < 0) return;
    int* d = static_cast<int*>(data);
    if (*d != value) {
        Log("REG %ls was %d, the game is told %d", name, *d, value);
        *d = value;
    }
}
using RegQueryFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
using RegGetFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPCWSTR, DWORD, LPDWORD, PVOID, LPDWORD);
static RegQueryFn g_origRegQuery;
static RegGetFn g_origRegGet;
static LSTATUS WINAPI HookRegQuery(HKEY k, LPCWSTR name, LPDWORD res, LPDWORD type, LPBYTE data, LPDWORD size) {
    const LSTATUS r = g_origRegQuery(k, name, res, type, data, size);
    // The caller may not ask for the type. These two settings are the only names touched, and always four bytes.
    if (r == 0 && (!type || *type == REG_DWORD) && (!size || *size == 4)) OverrideSetting(name, data);
    return r;
}
using RegQueryAFn = LSTATUS(WINAPI*)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
static RegQueryAFn g_origRegQueryA;
static LSTATUS WINAPI HookRegQueryA(HKEY k, LPCSTR name, LPDWORD res, LPDWORD type, LPBYTE data, LPDWORD size) {
    const LSTATUS r = g_origRegQueryA(k, name, res, type, data, size);
    if (r == 0 && name && (!type || *type == REG_DWORD) && (!size || *size == 4)) {
        wchar_t wide[64];
        if (MultiByteToWideChar(CP_ACP, 0, name, -1, wide, 64)) OverrideSetting(wide, data);
    }
    return r;
}
static LSTATUS WINAPI HookRegGet(HKEY k, LPCWSTR sub, LPCWSTR name, DWORD flags, LPDWORD type, PVOID data, LPDWORD size) {
    DWORD localType = 0;
    const LSTATUS r = g_origRegGet(k, sub, name, flags, type ? type : &localType, data, size);
    if (r == 0 && (type ? *type : localType) == REG_DWORD && (!size || *size == 4)) OverrideSetting(name, data);
    return r;
}
static void InstallRegHooks() {
    void* a = nullptr;
    void* b = nullptr;
    const MH_STATUS s1 = MH_CreateHookApiEx(L"kernelbase.dll", "RegQueryValueExW", reinterpret_cast<void*>(&HookRegQuery), reinterpret_cast<void**>(&g_origRegQuery), &a);
    const MH_STATUS s2 = MH_CreateHookApiEx(L"kernelbase.dll", "RegGetValueW", reinterpret_cast<void*>(&HookRegGet), reinterpret_cast<void**>(&g_origRegGet), &b);
    void* c = nullptr;
    const MH_STATUS s3 = MH_CreateHookApiEx(L"kernelbase.dll", "RegQueryValueExA", reinterpret_cast<void*>(&HookRegQueryA), reinterpret_cast<void**>(&g_origRegQueryA), &c);
    if (a) MH_EnableHook(a);
    if (b) MH_EnableHook(b);
    if (c) MH_EnableHook(c);
    Log("REG hooks %s %s %s", MH_StatusToString(s1), MH_StatusToString(s2), MH_StatusToString(s3));
}

// Runs on a thread of its own: `xr <scale percent>`.
static DWORD WINAPI XrStartThread(void* arg) {
    const int percent = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    if (!XrInit(g_dir.c_str())) return 0;
    int w = 0, h = 0;
    EyeSizeFor(percent, &w, &h);
    g_resActive = percent;
    Log("XR eye size %dx%d (%d percent of recommended)", w, h, percent);
    g_forceW = w;
    g_forceH = h;
    g_createViewKind = 1;  // kinds 3 and up turn particles black. Kinds below 2 get occlusion culling.
    g_shareLum = true;
    g_createW = w;
    g_createH = h;
    g_createKind = 1;
    {
        // Any texture the game has made leads to its device.
        void* r = nullptr;
        for (int i = 0; i < 600 && !r; ++i) {
            int tw = 0, th = 0;
            uint32_t st = 0;
            if (uint8_t* tex = UiTexture(0, &tw, &th)) r = TextureResource(tex, &st);
            if (!r) Sleep(50);
        }
        if (!r) {
            Log("XR no game texture found");
            return 0;
        }
        CaptureSetup(r);
    }
    for (int i = 0; i < 500 && !CaptureReady(); ++i) Sleep(20);
    if (!CaptureReady()) {
        Log("XR capture not ready");
        return 0;
    }
    if (!XrStartSession(CaptureDevice(), CaptureQueue(), w, h)) return 0;
    InstallFocusFix();
    CaptureNoVsync(true);
    CaptureSetPresentCallback(&OnPresentForXr);
    g_xrSession = true;
    Log("XR running");
    return 0;
}

// Coherent UI views: a table of 0x150 byte records. +0x20 render target data, whose first word is the colour texture.
static const size_t kUiViews = 0x687d310;
// Slot 5 is not a Coherent view: the game's own composite of its whole UI, the overlay the tone map blends in.
static uint8_t* OverlayTexture(int* w, int* h) {
    uint8_t* t = g_base + 0x67334c0;
    if (*reinterpret_cast<int*>(t + 0x400) == 0) return nullptr;
    uint8_t* tex = t + 0x230;
    if (w) SafeCopy(w, tex + 0x1d0, 4);
    if (h) SafeCopy(h, tex + 0x1d4, 4);
    return tex;
}
static uint8_t* UiTexture(int i, int* w, int* h) {
    if (i == 5) return OverlayTexture(w, h);
    uint8_t* v = g_base + kUiViews + static_cast<size_t>(i) * 0x150;
    uint8_t* rt = nullptr;
    if (!SafeCopy(&rt, v + 0x20, 8) || !rt) return nullptr;
    uint8_t* tex = nullptr;
    if (!SafeCopy(&tex, rt, 8) || !tex) return nullptr;
    SafeCopy(w, v + 300, 4);
    SafeCopy(h, v + 0x130, 4);
    return tex;
}

static void* TextureResource(uint8_t* tex, uint32_t* state) {
    uint8_t* wrap = nullptr;
    uint8_t* rec = nullptr;
    void* res = nullptr;
    // A render target struct, such as the overlay, keeps its wrapper at +0x88 (0x11df5a0 reads it there).
    const size_t wrapAt = tex == g_base + 0x67334c0 + 0x230 ? 0x88 : 0x40;
    if (!SafeCopy(&wrap, tex + wrapAt, 8) || !wrap || !SafeCopy(&rec, wrap + 0x38, 8) || !rec || !SafeCopy(&res, rec, 8) || !res) return nullptr;
    SafeCopy(state, rec + 0x28, 4);
    return res;
}

static void UiList(bool dump, const std::string& name) {
    std::vector<void*> res;
    std::vector<uint32_t> states;
    std::vector<std::wstring> paths;
    for (int i = 0; i < 64; ++i) {
        int w = 0, h = 0;
        uint8_t* tex = UiTexture(i, &w, &h);
        if (!tex) continue;
        uint32_t st = 0;
        void* r = TextureResource(tex, &st);
        Log("UI view %d %dx%d texture %p resource %p state %x", i, w, h, tex, r, st);
        if (dump && r) {
            res.push_back(r);
            states.push_back(st);
            paths.push_back(g_dir + L"vrlab_shots\\" + std::wstring(name.begin(), name.end()) + L"_ui" + std::to_wstring(i) + L".bmp");
        }
    }
    if (dump && !res.empty()) {
        std::vector<const wchar_t*> ptrs;
        for (auto& p : paths) ptrs.push_back(p.c_str());
        CreateDirectoryW((g_dir + L"vrlab_shots").c_str(), nullptr);
        Log("UI dump queued: %s", CaptureRequest(res.data(), states.data(), ptrs.data(), static_cast<int>(res.size())) ? "yes" : "no");
    }
}

static uint32_t g_w, g_h, g_k;
static float g_f;
static float g_hud[3];
static char g_text[64];
static int g_show;

static float g_fh[7];
static bool RunFocusCommand(const std::string& c) {
    unsigned v = 0;
    if (sscanf(c.c_str(), "lockfocus %u", &v) == 1) {
        g_lockFocus = v != 0;
        Log("FOCUS Lock focus %s (command)", g_lockFocus.load() ? "On" : "Off");
    } else if (sscanf(c.c_str(), "lockmouse %u", &v) == 1) {
        g_lockMouse = v != 0;
        Log("MOUSE Lock mouse %s (command)", g_lockMouse.load() ? "On" : "Off");
    } else if (sscanf(c.c_str(), "blockwinkey %u", &v) == 1) {
        g_blockWinKey = v != 0;
        Log("WINKEY Block Windows key %s (command)", g_blockWinKey.load() ? "On" : "Off");
    } else if (sscanf(c.c_str(), "keyrelease %u", &v) == 1) {
        g_keyRelease = v != 0;
        Log("KEYS release after focus loss %s (command)", g_keyRelease.load() ? "On" : "Off");
    } else if (c == "winkeystats") {
        Log("WINKEY stats: setting %s, hook %s, VR %s, game in front %s, keys seen %llu, Windows key events seen %llu, blocked %llu; thread %lu, loops %llu, messages %llu", g_blockWinKey.load() ? "On" : "Off",
            g_winHook ? "in" : "out", g_xrSession.load() ? "on" : "off", g_realFront.load() ? "yes" : "no", static_cast<unsigned long long>(g_winHookCalls.load()),
            static_cast<unsigned long long>(g_winHookWin.load()), static_cast<unsigned long long>(g_winBlocked.load()), g_winThreadId.load(),
            static_cast<unsigned long long>(g_winLoops.load()), static_cast<unsigned long long>(g_winMsgs.load()));
    } else if (c == "keysheld") {
        Log("KEYS the game holds now: %s", HeldList().c_str());
    } else if (c == "focusstats") {
        LogFocusStats();
    } else {
        return false;
    }
    return true;
}
static void RunCommand(const std::string& c) {
    Log("CMD %s", c.c_str());
    if (RunFocusCommand(c)) return;
    if (c == "probe") LogView();
    else if (c == "manager") LogManager();
    else if (c == "stats") LogStats();
    else if (sscanf(c.c_str(), "eye %u %u %u", &g_w, &g_h, &g_k) == 3) {
        g_createW = g_w;
        g_createH = g_h;
        g_createKind = g_k;
        g_wantCreate = 1;
    } else if (sscanf(c.c_str(), "viewkind %u", &g_w) == 1) g_createViewKind = g_w;
    else if (sscanf(c.c_str(), "xr %u", &g_w) == 1) StartXr(g_w);
    else if (sscanf(c.c_str(), "pace %u", &g_w) == 1) g_pace = g_w != 0;
    else if (sscanf(c.c_str(), "sharelum %u", &g_w) == 1) g_shareLum = g_w != 0;
    else if (sscanf(c.c_str(), "tonefix %u", &g_w) == 1) g_toneFix = g_w != 0;
    else if (sscanf(c.c_str(), "keepfocus %u", &g_w) == 1) g_keepFocus = g_w != 0;

    else if (sscanf(c.c_str(), "level %u", &g_w) == 1) g_levelCamera = static_cast<int>(g_w);
    else if (sscanf(c.c_str(), "lensfix %u", &g_w) == 1) g_lensFix = g_w != 0;
    else if (sscanf(c.c_str(), "eyenoui %u", &g_w) == 1) g_eyeNoUi = g_w != 0;
    else if (sscanf(c.c_str(), "eyeui %u", &g_w) == 1) g_eyeDropUi = static_cast<int>(g_w % 3);
    else if (sscanf(c.c_str(), "modelnames %u", &g_w) == 1) g_modelNames = static_cast<int>(g_w);
    else if (sscanf(c.c_str(), "passlog %u", &g_w) == 1) g_passLog = static_cast<int>(g_w);
    else if (sscanf(c.c_str(), "vfxlog %u", &g_w) == 1) g_vfxLog = static_cast<int>(g_w);
    else if (sscanf(c.c_str(), "vfxslot %d", &g_show) == 1) g_vfxSkipSlot = g_show;
    else if (sscanf(c.c_str(), "vfxtype %d", &g_show) == 1) g_vfxSkipType = g_show;
    else if (sscanf(c.c_str(), "vfxf60 %x", &g_w) == 1) g_vfxSkipF60 = g_w;
    else if (sscanf(c.c_str(), "vfxskip %u", &g_w) == 1 && g_w < 256) g_vfxSkipBits[g_w / 64].fetch_or(1ull << (g_w % 64));
    else if (sscanf(c.c_str(), "vfxkeep %u", &g_w) == 1 && g_w < 256) g_vfxSkipBits[g_w / 64].fetch_and(~(1ull << (g_w % 64)));
    else if (sscanf(c.c_str(), "modeldrop %63s", g_text) == 1) {
        std::lock_guard<std::mutex> l(g_modelDropLock);
        if (!strcmp(g_text, "-")) g_modelDrop.clear(); else g_modelDrop.push_back(g_text);
        g_modelDropAny = !g_modelDrop.empty();
        Log("MODELDROP %s (%zu in list)", g_text, g_modelDrop.size());
    }
    else if (sscanf(c.c_str(), "passskip %x", &g_w) == 1) g_passSkipBits[(g_w & 0xff) / 64].fetch_or(1ull << ((g_w & 0xff) % 64));
    else if (sscanf(c.c_str(), "passkeep %x", &g_w) == 1) g_passSkipBits[(g_w & 0xff) / 64].fetch_and(~(1ull << ((g_w & 0xff) % 64)));
    else if (sscanf(c.c_str(), "fg %u %u %u", &g_w, &g_h, &g_k) == 3) {
        g_fgMode = static_cast<int>(g_w) % 3;
        g_fgPreset = static_cast<int>(g_h) % 3;
        g_fgScale = static_cast<int>(g_k) % 4;
        OfxrApply();
    }
    else if (sscanf(c.c_str(), "fgtype %u", &g_w) == 1) {
        g_fgType = static_cast<int>(g_w) % 4;
        OfxrApply();
    }
    else if (sscanf(c.c_str(), "fgpace %u", &g_w) == 1) {
        g_fgDirector = g_w != 0;
        OfxrPacingUpdate();
    }
    else if (sscanf(c.c_str(), "alternate %u", &g_w) == 1) {
        g_alternateSetting = g_w != 0;
        g_rebuildSetting = g_w == 2;
        XrRebuildSetMode(g_w == 2 ? 1 : 0);
    }
    else if (sscanf(c.c_str(), "rbtest %u", &g_w) == 1) {
        XrRebuildSetMode(g_w ? 1 : (g_rebuildSetting ? 1 : 0));
        XrRebuildTest(g_w != 0);
    }
    else if (sscanf(c.c_str(), "rbstage %u", &g_w) == 1) XrRebuildStage(static_cast<int>(g_w));
    else if (sscanf(c.c_str(), "rborder %u", &g_w) == 1) XrRebuildOrder(static_cast<int>(g_w));
    else if (sscanf(c.c_str(), "rbmotion %u %f %f", &g_w, &g_f, &g_fh[0]) == 3) XrRebuildMotion(static_cast<int>(g_w), g_f, g_fh[0]);
    else if (sscanf(c.c_str(), "rbfill %u %u %f", &g_w, &g_h, &g_f) == 3) XrRebuildFill(static_cast<int>(g_w), static_cast<int>(g_h), g_f);
    else if (sscanf(c.c_str(), "rbedge %u", &g_w) == 1) XrRebuildEdge(static_cast<int>(g_w));
    else if (sscanf(c.c_str(), "rbband %u", &g_w) == 1) XrRebuildBand(static_cast<int>(g_w));
    else if (sscanf(c.c_str(), "rbview %u", &g_w) == 1) XrRebuildDebugView(g_w != 0);
    else if (sscanf(c.c_str(), "rbprevheld %u", &g_w) == 1) XrRebuildUsePrevHeld(g_w != 0);
    else if (sscanf(c.c_str(), "rbstats %u", &g_w) == 1) XrRebuildStats(g_w != 0);
    else if (sscanf(c.c_str(), "rbobj %f", &g_f) == 1) XrRebuildObjFactor(g_f);
    else if (sscanf(c.c_str(), "mvfix %u %f %u", &g_w, &g_f, &g_h) == 3) MvFixSetMode(static_cast<int>(g_w), g_f, static_cast<int>(g_h));
    else if (c == "rbalt off") {
        const float off[6] = {-1, 0, 0, 0, 0, 0};
        XrRebuildAlt(off);
    } else if (float v[6]; sscanf(c.c_str(), "rbalt %f %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) XrRebuildAlt(v);
    else if (sscanf(c.c_str(), "dlsspreset %u", &g_w) == 1) {
        g_dlssPreset = static_cast<int>(g_w);
        Log("DLSS preset forced %d (0 the game's; takes effect when the game next sets its options)", g_dlssPreset.load());
    }
    else if (sscanf(c.c_str(), "rbfill %u %u", &g_w, &g_h) == 2) XrRebuildFill(static_cast<int>(g_w), static_cast<int>(g_h), -1.f);
    else if (sscanf(c.c_str(), "slconst %u", &g_w) == 1) g_slConstLogLeft = static_cast<int>(g_w);
    else if (sscanf(c.c_str(), "rbshot %63s", g_text) == 1) g_rbShotName = g_text;
    else if (sscanf(c.c_str(), "sltag %u", &g_w) == 1) { g_slTagLogLeft = static_cast<int>(g_w); g_slEvalLogLeft = static_cast<int>(g_w); }
    else if (sscanf(c.c_str(), "eyedefer %u", &g_w) == 1) g_eyeDefer = g_w != 0;
    else if (sscanf(c.c_str(), "eyeshare %u", &g_w) == 1) g_eyeShare = g_w != 0;
    else if (c == "gsdump") g_gsWanted = 1;
    else if (c == "gsapply") g_gsWanted = 2;
    else if (sscanf(c.c_str(), "picture %u", &g_w) == 1) XrPictureSet(static_cast<int>(g_w));
    else if (sscanf(c.c_str(), "picdump %63s", g_text) == 1) {
        const std::wstring name(g_text, g_text + strlen(g_text));
        XrPictureDump((g_dir + L"vrlab_shots\\" + name).c_str());
    }
    else if (sscanf(c.c_str(), "reticle %u", &g_w) == 1) {
        g_reticleMode = static_cast<int>(g_w);
        Log("RETICLE mode %d", g_reticleMode.load());
    }
    else if (sscanf(c.c_str(), "flatwiden %u", &g_w) == 1) {
        g_flatWiden = std::clamp(static_cast<int>(g_w), 50, 300);
        Log("MAIN flat camera widen %d", g_flatWiden.load());
    }
    else if (sscanf(c.c_str(), "mainpin %f", &g_f) == 1) {
        g_mainPinhole = g_f;
        Log("MAIN pinhole set %.4f", g_f);
    }
    else if (sscanf(c.c_str(), "eyelod %x %f", &g_w, &g_f) == 2) {
        g_eyeLodOff = g_w;
        g_eyeLod = g_f;
        Log("EYE field +%#x forced %.3f at submit (0 = the game's)", g_w, g_f);
    }
    else if (c == "viewinfo") {
        uint8_t* const vs[3] = {ActiveView(), g_eyeA.load(), g_eyeB.load()};
        for (uint8_t* v : vs) {
            if (!v) continue;
            Log("VIEWINFO %p occlusion %p lens lod %.3f scale %.3f share flag %u flags %#x", v, *reinterpret_cast<void**>(v + 0x1bf0), *reinterpret_cast<float*>(v + 0x1d14), *reinterpret_cast<float*>(v + 0x1d18), *(v + 0x11da), *reinterpret_cast<uint32_t*>(v + 0x16ccc));
        }
    }
    else if (c == "dredtest") {
        // Lab: removes the device on purpose, to prove the report works.
        ID3D12Device5* d5 = nullptr;
        if (CaptureDevice() && SUCCEEDED(static_cast<ID3D12Device*>(CaptureDevice())->QueryInterface(IID_PPV_ARGS(&d5))) && d5) d5->RemoveDevice();
    }
    else if (sscanf(c.c_str(), "maineveryframe %u", &g_w) == 1) g_mainEveryOverride = g_w != 0;
    else if (sscanf(c.c_str(), "overlap %u", &g_w) == 1) XrSetOverlap(g_w != 0);
    else if (c == "seqlog") {
        g_seqAt = 0;
        g_seqLeft = 1;
    }
    else if (sscanf(c.c_str(), "lumfrom %u", &g_w) == 1) g_lumFrom = static_cast<int>(g_w);
    else if (sscanf(c.c_str(), "hudview %u", &g_w) == 1) {
        g_hudView = static_cast<int>(g_w % 3);
        ApplyHudView();
        Log("HUDVIEW %d", g_hudView.load());
    }
    else if (sscanf(c.c_str(), "mainmask %x", &g_w) == 1) {
        Log("MAINMASK game's own %x, now %x", g_mainMaskSeen.load(), g_w);
        g_mainMask = g_w;
    }
    else if (sscanf(c.c_str(), "stacks game %u", &g_w) == 1) {
        g_stackWhich = 0;
        g_stackWant = static_cast<int>(g_w);
    }
    else if (sscanf(c.c_str(), "stacks render %u", &g_w) == 1) {
        g_stackWhich = 1;
        g_stackWant = static_cast<int>(g_w);
    }
    else if (sscanf(c.c_str(), "stacks top %u", &g_w) == 1) {
        g_stackWhich = 2;
        g_stackWant = static_cast<int>(g_w);
    }
    else if (sscanf(c.c_str(), "querynospin %u", &g_w) == 1) g_queryNoSpin = g_w != 0;
    else if (sscanf(c.c_str(), "querymode %u", &g_w) == 1) {
        g_queryMode = static_cast<int>(g_w);
        Log("QUERIES mode %s", g_w == 1 ? "deferred" : "game's wait");
    }
    else if (sscanf(c.c_str(), "handoff %u", &g_w) == 1) {
        g_frameHandoffXr = g_w != 0;
        XrSetEndOnWorker(g_w != 0);
    }
    else if (sscanf(c.c_str(), "occlskip %u", &g_w) == 1) g_occlSkip = static_cast<int>(g_w % 3);
    else if (sscanf(c.c_str(), "querydump %u", &g_w) == 1) g_queryDump = static_cast<int>(g_w);
    else if (sscanf(c.c_str(), "pixcapture %u %63s", &g_w, g_text) == 2) {
        // Lab: PIX programmatic capture straight to a file, needs [Lab] PixCapturer=1 at launch.
        const HMODULE pix = GetModuleHandleW(L"WinPixGpuCapturer.dll");
        using CaptureFn = HRESULT(WINAPI*)(PCWSTR, UINT32);
        const auto capture = pix ? reinterpret_cast<CaptureFn>(GetProcAddress(pix, "CaptureNextFrame")) : nullptr;
        const std::string name(g_text);
        const std::wstring path = g_dir + L"vrlab_shots\\" + std::wstring(name.begin(), name.end()) + L".wpix";
        const HRESULT hr = capture ? capture(path.c_str(), g_w) : E_FAIL;
        Log("PIX capture of %u frames to %ls: %08lx", g_w, path.c_str(), static_cast<unsigned long>(hr));
    }
    else if (c == "seqcount") {
        Log("SEQCOUNT T %u M %u s %u A %u B %u m %u x %u G %u P %u o %u n %u c %u", g_seqCount['T'].exchange(0), g_seqCount['M'].exchange(0), g_seqCount['s'].exchange(0), g_seqCount['A'].exchange(0), g_seqCount['B'].exchange(0), g_seqCount['m'].exchange(0), g_seqCount['x'].exchange(0), g_seqCount['G'].exchange(0), g_seqCount['P'].exchange(0), g_seqCount['o'].exchange(0), g_seqCount['n'].exchange(0), g_seqCount['c'].exchange(0));
    }
    else if (c == "fgstate") OfxrLogState("now");
    else if (sscanf(c.c_str(), "mirror %u", &g_w) == 1) g_mirrorEye = g_w != 0;
    else if (sscanf(c.c_str(), "eyeskip %u", &g_w) == 1) {
        // Lab: stop drawing an eye, to see what it costs. 1 right, 2 both, 0 neither.
        std::lock_guard<std::mutex> l(g_eyesLock);
        if (g_eyes.size() >= 2) {
            uint32_t& fa = *reinterpret_cast<uint32_t*>(g_eyes[0] + 0x16ccc);
            uint32_t& fb = *reinterpret_cast<uint32_t*>(g_eyes[1] + 0x16ccc);
            fb = g_w >= 1 ? (fb | 1u) : (fb & ~1u);
            fa = g_w >= 2 ? (fa | 1u) : (fa & ~1u);
        }
    }
    else if (c == "hudshot") g_wantHudShot = 1;
    else if (c == "snapshot") CreateThread(nullptr, 0, SnapshotThread, nullptr, 0, nullptr);
    else if (sscanf(c.c_str(), "probes %u", &g_w) == 1) g_labProbes = g_w != 0;
    else if (sscanf(c.c_str(), "hudafter %63s", g_text) == 1) {
        static std::wstring p;
        p = g_dir + L"vrlab_shots\\" + std::wstring(g_text, g_text + strlen(g_text)) + L".bmp";
        XrDumpHudAfter(p.c_str());
    }
    else if (sscanf(c.c_str(), "skipmain %u", &g_w) == 1) g_skipMain = static_cast<int>(g_w);
    else if (sscanf(c.c_str(), "vendortest %u", &g_w) == 1) g_forceVendor = g_w != 0;
    else if (sscanf(c.c_str(), "aimdot %u", &g_w) == 1) g_aimDot = static_cast<int>(g_w);
    else if (c == "aiminfo") {
        uint8_t* m = ActiveView();
        const float* v = m ? reinterpret_cast<const float*>(m) : nullptr;
        if (v) Log("AIM room %.4f %.4f %.4f camera forward %.4f %.4f %.4f", g_aimRoom[0], g_aimRoom[1], g_aimRoom[2], v[8], v[9], v[10]);
    }
    else if (c == "padinfo") {
        Log("PADINFO WGI gamepad reads %u, raw reads %u, blocked %u", g_wgiGamepadCalls.load(), g_wgiRawCalls.load(), g_wgiBlocked.load());
        Log("PADINFO XInput calls: 1_4 %u, 1_3 %u, 9_1_0 %u, 1_4 Ex %u, 1_3 Ex %u", g_xinputCalls[0].load(), g_xinputCalls[1].load(), g_xinputCalls[2].load(), g_xinputCalls[3].load(), g_xinputCalls[4].load());
        for (const wchar_t* n : {L"sdl2.dll", L"sdl3.dll", L"libScePad.dll", L"GameInput.dll", L"hid.dll", L"dinput8.dll", L"Windows.Gaming.Input.dll", L"steam_api64.dll", L"nvapi64.dll"}) Log("PADINFO module %ls %p", n, GetModuleHandleW(n));
    } else if (c == "menu") {
        if (g_menuOpen) MenuClose();
        else MenuOpen();
    } else if (sscanf(c.c_str(), "menutab %d", reinterpret_cast<int*>(&g_w)) == 1) {
        MenuTabStep(static_cast<int>(g_w));
    } else if (sscanf(c.c_str(), "menurow %d", reinterpret_cast<int*>(&g_w)) == 1) {
        MenuRowStep(static_cast<int>(g_w));
    } else if (sscanf(c.c_str(), "menuchange %d", reinterpret_cast<int*>(&g_w)) == 1) {
        MenuChange(static_cast<int>(g_w));
    } else if (sscanf(c.c_str(), "menushot %63s", g_text) == 1) {
        MenuDraw();
        const std::wstring path = g_dir + L"vrlab_shots\\" + std::wstring(g_text, g_text + strlen(g_text)) + L".raw";
        if (FILE* f = _wfopen(path.c_str(), L"wb")) {
            fwrite(g_menuImage.data(), 4, g_menuImage.size(), f);
            fclose(f);
            Log("MENU shot %dx%d", kMenuW, kMenuH);
        }
    }
    else if (sscanf(c.c_str(), "eyejitter %u", &g_w) == 1) g_eyeJitter = static_cast<int>(g_w);
    else if (sscanf(c.c_str(), "eyedlss %u", &g_w) == 1) g_eyeDlss = g_w != 0;
    else if (c == "slinfo") {
        Log("SLINFO evaluate %u, on eye viewports %u, constants %u, options %u", g_slCount[0].load(), g_slCount[3].load(), g_slCount[2].load(), g_slCount[4].load());
        uint8_t* app = *reinterpret_cast<uint8_t**>(g_base + 0x684bda0);
        if (app) {
            uint8_t* up = *reinterpret_cast<uint8_t**>(app + 0xe0);
            if (up) {
                size_t* vt = *reinterpret_cast<size_t**>(up);
                Log("SLINFO upscaler %p vtable rva %zx, +0x28 rva %zx", up, reinterpret_cast<uint8_t*>(vt) - g_base, static_cast<size_t>(vt[5] - reinterpret_cast<size_t>(g_base)));
            }
        }
        g_slLogLeft = 20;
    } else if (c == "aainfo") {
        auto u8at = [](size_t rva) { return static_cast<unsigned>(*(g_base + rva)); };
        auto i32at = [](size_t rva) { return *reinterpret_cast<int*>(g_base + rva); };
        Log("AAINFO pass type %d, aa type %d, flags %u %u %u, global render %d x %d, taa ring %d, frame %d", i32at(0x6732b8c), i32at(0x533959c), u8at(0x53395e9), u8at(0x53395a4), u8at(0x6733634), i32at(0x67334c0), i32at(0x67334c4), i32at(0x533b8ec), i32at(0x6794fe8));
        if (uint8_t* m = ActiveView()) {
            float jx = 0, jy = 0;
            reinterpret_cast<JitterFn>(g_base + kJitter.rva)(m, &jx, &jy);
            Log("AAINFO main size %.1f %.1f jitter %.7f %.7f, in eye pixels %.3f %.3f", *reinterpret_cast<float*>(m + 0x448), *reinterpret_cast<float*>(m + 0x44c), jx, jy, jx * g_forceW * 0.5f, jy * g_forceH * 0.5f);
        }
        std::lock_guard<std::mutex> l(g_eyesLock);
        if (!g_eyes.empty()) {
            uint8_t* e = g_eyes[0];
            float jx = 0, jy = 0;
            reinterpret_cast<JitterFn>(g_base + kJitter.rva)(e, &jx, &jy);
            Log("AAINFO eye size %.1f %.1f own jitter %.7f %.7f buffers %p", *reinterpret_cast<float*>(e + 0x448), *reinterpret_cast<float*>(e + 0x44c), jx, jy, *reinterpret_cast<void**>(e + 0x1690));
        }
    }
    else if (c == "fakehead off") XrFakeHead(false, 0, 0, 0, 0, 0, 0, 0);
    else if (c == "fakelens off") XrFakeLens(false, -1, 1, 1, -1);
    else if (sscanf(c.c_str(), "fakehead %f %f %f %f %f %f %f", &g_fh[0], &g_fh[1], &g_fh[2], &g_fh[3], &g_fh[4], &g_fh[5], &g_fh[6]) == 7) XrFakeHead(true, g_fh[0], g_fh[1], g_fh[2], g_fh[3], g_fh[4], g_fh[5], g_fh[6]);
    else if (sscanf(c.c_str(), "fakelens %f %f %f %f", &g_fh[0], &g_fh[1], &g_fh[2], &g_fh[3]) == 4) XrFakeLens(true, g_fh[0], g_fh[1], g_fh[2], g_fh[3]);
    else if (sscanf(c.c_str(), "uicount %u", &g_w) == 1) g_uiCount = static_cast<int>(g_w);
    else if (sscanf(c.c_str(), "restflat %u", &g_w) == 1) g_restFlat = g_w != 0;
    else if (sscanf(c.c_str(), "novsync %u", &g_w) == 1) CaptureNoVsync(g_w != 0);
    else if (sscanf(c.c_str(), "hud %f %f %f", &g_hud[0], &g_hud[1], &g_hud[2]) == 3) XrSetHud(g_hud[0], g_hud[1], g_hud[2]);
    else if (c == "recenter") g_wantRecenter = true;
    else if (sscanf(c.c_str(), "scale %f", &g_f) == 1) g_worldScale = g_f;
    else if (c == "d3d") {
        std::lock_guard<std::mutex> l(g_eyesLock);
        void* r = g_eyes.empty() ? nullptr : EyeTexture(g_eyes[0]);
        Log("D3D start from %p", r);
        if (r) CaptureSetup(r);
    } else if (sscanf(c.c_str(), "stereo %f", &g_f) == 1) {
        g_ipd = g_f;
        g_copyCamera = false;
        g_xrEyes = false;
        g_stereo = true;
    } else if (sscanf(c.c_str(), "dump %63s", g_text) == 1) DumpEyes(g_text);
    else if (c == "texinfo") TexInfo();
    else if (c == "uilist") UiList(false, "");
    else if (c == "camtree") g_wantCamTree = true;
    else if (sscanf(c.c_str(), "uidump %63s", g_text) == 1) UiList(true, g_text);
    else if (c == "lens") {
        if (uint8_t* m = ActiveView()) {
            const float* v = reinterpret_cast<const float*>(m + 0x3f8);
            Log("LENS near %.4f far %.4f edges %.5f %.5f %.5f %.5f fov %.4f %.4f %.4f aspect %.4f", v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9]);
        }
    }
    else if (c == "copy 1") g_copyCamera = true;
    else if (c == "copy 0") g_copyCamera = false;
    else if (sscanf(c.c_str(), "show %d", &g_show) == 1) *reinterpret_cast<int*>(g_base + kShowSlot) = g_show;
    else if (sscanf(c.c_str(), "emask %x", &g_w) == 1) {
        std::lock_guard<std::mutex> l(g_eyesLock);
        for (uint8_t* eye : g_eyes) *reinterpret_cast<uint32_t*>(eye + 0x16cd4) = g_w;
    }
}

// ---- read-only probe: which methods of a class run, and when. Swaps vtable slots for a stub that counts and jumps on. ----
struct VtProbe {
    const char* name;
    size_t rva;
    std::vector<volatile uint64_t*> counters;
    std::vector<uint64_t> last;
};
static std::vector<VtProbe> g_vtProbes;
static void VtProbeAdd(const char* name, size_t rva) {
    VtProbe probe{name, rva, {}, {}};
    void** vt = reinterpret_cast<void**>(g_base + rva);
    uint8_t* page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!page) return;
    uint8_t* out = page;
    for (int i = 0; i < 64; ++i) {
        uint8_t* target = static_cast<uint8_t*>(vt[i]);
        if (target < g_base + 0x1000 || target >= g_base + 0x2e36000) break;  // past the end of the vtable: not in .text
        // Data: counter, then original. Code: lock inc qword [rip+counter]; jmp [rip+original].
        auto* counter = reinterpret_cast<volatile uint64_t*>(out);
        *reinterpret_cast<uint64_t*>(out) = 0;
        *reinterpret_cast<void**>(out + 8) = target;
        uint8_t* code = out + 16;
        const uint8_t inc[] = {0xf0, 0x48, 0xff, 0x05};
        memcpy(code, inc, 4);
        *reinterpret_cast<int32_t*>(code + 4) = static_cast<int32_t>(out - (code + 8));
        code[8] = 0xff;
        code[9] = 0x25;
        *reinterpret_cast<int32_t*>(code + 10) = static_cast<int32_t>((out + 8) - (code + 14));
        out += 32;
        DWORD old = 0;
        VirtualProtect(&vt[i], 8, PAGE_READWRITE, &old);
        vt[i] = code;
        VirtualProtect(&vt[i], 8, old, &old);
        probe.counters.push_back(counter);
        probe.last.push_back(0);
    }
    Log("VTPROBE %s rva %zx: %zu methods", name, rva, probe.counters.size());
    g_vtProbes.push_back(std::move(probe));
}
static void VtProbeReport() {
    for (VtProbe& p : g_vtProbes) {
        char line[512];
        int n = 0;
        for (size_t i = 0; i < p.counters.size() && n < 480; ++i) {
            const uint64_t c = *p.counters[i];
            if (c != p.last[i]) {
                n += sprintf_s(line + n, sizeof(line) - n, " %zu:%llu", i, static_cast<unsigned long long>(c - p.last[i]));
                p.last[i] = c;
            }
        }
        if (n) Log("VTC %s%s", p.name, line);
    }
}

static DWORD WINAPI ProbeThread(void*) {
    {
        const std::wstring early = g_dir + L"RiftApartVR.ini";
        // The game's own DLSS menu is the only control. Old EyeDLSS and EyeDLSSScene values in the ini are ignored: a size far
        // from the game's mode stops DLSS running in the eyes, with no error.
        g_regForce = !g_eyeDlss && GetPrivateProfileIntW(L"VR", L"ForceGameAA", 1, early.c_str()) != 0;
        g_skipLauncher = GetPrivateProfileIntW(L"VR", L"SkipLauncher", 1, early.c_str()) != 0;
        g_smallFlat = GetPrivateProfileIntW(L"VR", L"SmallFlatView", 1, early.c_str()) != 0;
        g_hudView = 0;  // Light, the only choice since build 99 (row removed); lab command hudview still works
        g_queryNoSpin = false;  // test row removed in build 99; lab command querynospin still works
        g_occlSkip = 0;  // test row removed in build 99; lab command occlskip still works
        g_menuSound = static_cast<int>(GetPrivateProfileIntW(L"VR", L"MenuSound", 2, early.c_str())) & 3;
        g_menuKey = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"VR", L"MenuKey", VK_INSERT, early.c_str())), 1, 254);
        g_frameHandoffXr = GetPrivateProfileIntW(L"VR", L"FrameHandoffXr", 0, early.c_str()) != 0;
        if (GetPrivateProfileIntW(L"VR", L"MotionFix", 1, early.c_str()) == 0) MvFixSetMode(0, 2.f, 1);
        g_dlssPreset = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"VR", L"DlssPreset", 0, early.c_str())), 0, 15);
        g_hudHoleIdle = GetPrivateProfileIntW(L"VR", L"HudHoleIdle", 0, early.c_str()) != 0 ? 1 : 0;
        g_reticleMode = GetPrivateProfileIntW(L"VR", L"HideGameReticle", 1, early.c_str()) != 0 ? 7 : 0;
        g_flatWiden = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"VR", L"FlatCameraWiden", 100, early.c_str())), 50, 300);
        g_queryMode = static_cast<int>(GetPrivateProfileIntW(L"VR", L"QueryDeferred", 0, early.c_str())) != 0 ? 1 : 0;
        Log("OCCLWAIT mode %d", g_occlSkip.load());
        Log("QUERYWAIT %s", g_queryNoSpin.load() ? "off" : "on");
        ApplyHudView();
        Log("HUDVIEW %d", g_hudView.load());
        g_cutsceneCamera = static_cast<int>(GetPrivateProfileIntW(L"VR", L"CutsceneCamera", 0, early.c_str())) % 3;
        CreateThread(nullptr, 0, ThreadSampler, nullptr, 0, nullptr);
        CreateThread(nullptr, 0, StackSampler, nullptr, 0, nullptr);
        // Lab only: PIX's GPU capture layer must be in the process before the game makes its device. RigB path, off by default.
        g_autoStacks = GetPrivateProfileIntW(L"Lab", L"AutoStacks", 0, early.c_str()) != 0;
        if (GetPrivateProfileIntW(L"Lab", L"PixCapturer", 0, early.c_str()) != 0) {
            const HMODULE pix = LoadLibraryW(L"C:\\VRLab\\bin\\pix\\Microsoft PIX\\2603.25\\WinPixGpuCapturer.dll");
            Log("PIX capturer %s", pix ? "loaded" : "not loaded");
        }
        if (GetPrivateProfileIntW(L"VR", L"DeviceDiagnostics", 1, early.c_str()) != 0) {
            DredEnable();
            CreateThread(nullptr, 0, DredWatch, nullptr, 0, nullptr);
        }
        ApplyVrGameSettings(early.c_str());
        MH_Initialize();
        InstallRegHooks();
    }
    FindSections();
    FindActiveView();
    InstallHooks();
    const std::wstring ini = g_dir + L"RiftApartVR.ini";
    g_iniPath = ini;
    g_skipLauncherSetting = GetPrivateProfileIntW(L"VR", L"SkipLauncher", 1, ini.c_str()) != 0;
    g_vendorOn = GetPrivateProfileIntW(L"VR", L"VendorScreen", 1, ini.c_str()) != 0;
    g_fgMode = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"VR", L"FrameGen", 0, ini.c_str())), 0, 2);
    g_fgPreset = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"VR", L"FrameGenQuality", 1, ini.c_str())), 0, 2);
    g_fgScale = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"VR", L"FrameGenDetail", 2, ini.c_str())), 0, 3);
    g_fgType = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"VR", L"FrameGenType", 0, ini.c_str())), 0, 3);
    if (g_fgType == 1) g_fgType = 0;  // FSR 3.1 is gone: Optical flow
    g_fgTypeAtLaunch = g_fgType;
    g_fgDirector = GetPrivateProfileIntW(L"VR", L"FrameGenDirector", 0, ini.c_str()) != 0;
    // Frame overlap is no longer a menu row: it made no measurable difference. Always off; lab command "overlap 1" for tests.
    g_overlapSetting = false;
    XrSetOverlap(false);
    XrSetEndOnWorker(g_frameHandoffXr.load());
    {
        UINT alt = GetPrivateProfileIntW(L"VR", L"AlternateEye", 2, ini.c_str());  // Depth Based is the default (Steve, 2026-11-08)
        if (alt != 0 && g_fgMode != 0) {
            Log("INI frame generation and alternate eye were both on: alternate eye off");
            alt = 0;
            WritePrivateProfileStringW(L"VR", L"AlternateEye", L"0", ini.c_str());
        }
        g_alternateSetting = alt != 0;
        if (alt == 1) {  // an ini saved when Basic still existed
            Log("INI AlternateEye 1 (Basic) is gone: Depth Based");
            alt = 2;
            WritePrivateProfileStringW(L"VR", L"AlternateEye", L"2", ini.c_str());
        }
        g_rebuildSetting = alt == 2;
        XrRebuildSetMode(alt == 2 ? 1 : 0);
    }
    g_aimDot = static_cast<int>(GetPrivateProfileIntW(L"VR", L"AimDot", 1, ini.c_str()));
    g_heatEffect = GetPrivateProfileIntW(L"VR", L"HeatDistortion", 0, ini.c_str()) != 0 ? 1 : 0;
    Log("HEAT distortion effect %s at start", g_heatEffect.load() ? "on" : "off");
    g_lockFocus = GetPrivateProfileIntW(L"VR", L"LockFocus", 0, ini.c_str()) != 0;
    g_lockMouse = GetPrivateProfileIntW(L"VR", L"LockMouse", 0, ini.c_str()) != 0;
    g_blockWinKey = GetPrivateProfileIntW(L"VR", L"BlockWinKey", 0, ini.c_str()) != 0;
    Log("FOCUS Lock focus %s, Lock mouse %s, Block Windows key %s at start", g_lockFocus.load() ? "On" : "Off", g_lockMouse.load() ? "On" : "Off", g_blockWinKey.load() ? "On" : "Off");
    if (HANDLE t = CreateThread(nullptr, 0, WinKeyThread, nullptr, 0, nullptr)) CloseHandle(t);
    XrPictureSet(static_cast<int>(GetPrivateProfileIntW(L"VR", L"Picture", 0, ini.c_str())));
    g_labProbes = GetPrivateProfileIntW(L"VR", L"LabProbes", 0, ini.c_str()) != 0;
    XrSetStatsEvery(g_labProbes.load() ? 5000u : 30000u);
    MvFixSetLogEvery(g_labProbes.load() ? 400u : 4800u);
    g_skipLauncher = g_skipLauncherSetting;
    InstallSlProbe();
    if (GetPrivateProfileIntW(L"VR", L"VtProbe", 0, ini.c_str())) {
        VtProbeAdd("CameraCinematic", 0x2ee2ae0);
        VtProbeAdd("GameCamera", 0x2ee3258);
        VtProbeAdd("LookCamera", 0x2ee36b0);
        VtProbeAdd("StrafeCamera", 0x2ee3fa8);
        VtProbeAdd("RelativeAnimCamera", 0x45acda0);
        VtProbeAdd("PlacedCamera", 0x45ac578);
        VtProbeAdd("FixedCamera", 0x45ac600);
        VtProbeAdd("PanCamera", 0x45ac698);
        VtProbeAdd("SplineCameraFly", 0x45ace40);
        VtProbeAdd("DualSplineCameraFly", 0x45abb80);
        VtProbeAdd("CollisionPredictive", 0x2ee60c8);
    }
    InstallPadHooks();
    CreateThread(nullptr, 0, PadThread, nullptr, 0, nullptr);
    const bool autoStart = GetPrivateProfileIntW(L"VR", L"AutoStart", 1, ini.c_str()) != 0;
    const int resolution = GetPrivateProfileIntW(L"VR", L"Resolution", 100, ini.c_str());
    g_resNext = resolution;
    g_worldScale = GetPrivateProfileIntW(L"VR", L"WorldScalePercent", 300, ini.c_str()) / 100.0f;
    g_levelCamera = static_cast<int>(GetPrivateProfileIntW(L"VR", L"LevelCamera", 2, ini.c_str()));
    g_pace = GetPrivateProfileIntW(L"VR", L"Pace", 1, ini.c_str()) != 0;
    g_resolutionSetting = resolution;
    g_hudDistanceSetting = GetPrivateProfileIntW(L"VR", L"HudDistanceCm", 200, ini.c_str()) / 100.0f;
    XrSetHud(2.2f * g_hudDistanceSetting / 2.0f, g_hudDistanceSetting, 0.1f);
    Log("INI AutoStart %d Resolution %d WorldScale %.2f Pace %d", autoStart ? 1 : 0, resolution, g_worldScale.load(), g_pace.load() ? 1 : 0);
    Log("SETTINGS pitch %d hud %.2f m skip launcher %d | frame gen %d type %d quality %d detail %d pacing %s stereo %s | vendor %d aim dot %d cutscenes %d menu sound %d | hand-off %s queries %s",
        g_levelCamera.load(), g_hudDistanceSetting, g_skipLauncherSetting ? 1 : 0, g_fgMode, g_fgType, g_fgPreset, g_fgScale, g_fgDirector ? "Director" : "Framework",
        !g_alternateSetting ? "native" : g_rebuildSetting ? "alternate rebuild" : "alternate plain", g_vendorOn ? 1 : 0, g_aimDot.load(), g_cutsceneCamera.load(), g_menuSound.load(),
        g_frameHandoffXr.load() ? "XR thread" : "render thread", g_queryMode.load() == 1 ? "deferred" : "game's wait");
    const std::wstring cmdPath = g_dir + L"vrlab_command.txt";
    DeleteFileW(cmdPath.c_str());
    long pos = 0;
    ULONGLONG lastView = 0;
    for (;;) {
        Sleep(100);
        if (FILE* f = _wfopen(cmdPath.c_str(), L"rb")) {
            fseek(f, pos, SEEK_SET);
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                std::string s(line);
                while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
                if (!s.empty()) RunCommand(s);
            }
            pos = ftell(f);
            fclose(f);
        }
        const ULONGLONG now = GetTickCount64();
        {
            static ULONGLONG lastVt = 0;
            if (!g_vtProbes.empty() && now - lastVt >= 1000) {
                lastVt = now;
                VtProbeReport();
            }
        }
        {
            // Gravity boots: does the game's camera lean? Logged once a second when its right row leaves the level.
            static ULONGLONG lastRow = 0;
            if (g_labProbes && now - lastRow >= 1000) {
                lastRow = now;
                if (uint8_t* v = ActiveView()) {
                    float m[16];
                    if (SafeCopy(m, v, sizeof(m)) && fabsf(m[1]) > 0.03f) Log("CAMROW right %.3f %.3f %.3f down %.3f %.3f %.3f forward %.3f %.3f %.3f pos %.2f %.2f %.2f", m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10], m[12], m[13], m[14]);
                }
            }
        }
        {
            // When do the first game textures exist? Log once.
            static bool seenUi = false;
            if (!seenUi) {
                int w = 0, h = 0;
                if (uint8_t* tex = UiTexture(0, &w, &h)) {
                    uint32_t st = 0;
                    if (void* r = TextureResource(tex, &st)) {
                        seenUi = true;
                        Log("UI first texture %dx%d resource %p", w, h, r);
                        if (autoStart) {
                            Log("AUTOSTART at the first game texture");
                            StartXr(resolution);
                        }
                    }
                }
            }
        }
        {
            static ULONGLONG lastPerf = 0;
            // Every 30 s for players, every 5 s with LabProbes (Steve, 2026-11-11: no endless logging).
            if (now - lastPerf >= (g_labProbes.load() ? 5000u : 30000u)) {  // always: cheap counters, the main thing a player's log is read for
                lastPerf = now;
                const uint64_t n = g_perfFrames.exchange(0);
                if (n) {
                    const double f = static_cast<double>(n) * 1000.0;
                    if (g_dlssFreq) {
                        double ms[kDlssSlots] = {};
                        for (UINT v = 0; v < kDlssSlots; ++v) {
                            const uint64_t c = g_dlssCount[v].exchange(0), t = g_dlssTicks[v].exchange(0);
                            ms[v] = c ? static_cast<double>(t) / static_cast<double>(c) * 1000.0 / static_cast<double>(g_dlssFreq) : 0;
                        }
                        double copyMs = 0, betweenMs = 0;
                        XrCopyTimes(&copyMs, &betweenMs);
                        const uint64_t spanCount = g_eyeSpanCount.exchange(0), spanTicks = g_eyeSpanTicks.exchange(0);
                        const double spanMs = spanCount && g_dlssFreq ? static_cast<double>(spanTicks) / static_cast<double>(spanCount) * 1000.0 / static_cast<double>(g_dlssFreq) : 0;
                        {
                            // Pair each copy's start with the last right eye DLSS end before it.
                            UINT64 begins[32];
                            const int nb = XrCopyBegins(begins, 32);
                            double postSum = 0;
                            int postN = 0;
                            for (int bi = 0; bi < nb; ++bi) {
                                UINT64 best = 0;
                                for (const UINT64 re : g_rightEnds) if (re < begins[bi] && re > best) best = re;
                                if (best && begins[bi] - best < g_dlssFreq / 10) {
                                    postSum += static_cast<double>(begins[bi] - best);
                                    ++postN;
                                }
                            }
                            const double post = postN ? postSum / postN * 1000.0 / static_cast<double>(g_dlssFreq) : 0;
                            const uint64_t bc = g_splitBetweenCount.exchange(0), bt = g_splitBetweenTicks.exchange(0);
                            const double between = bc ? static_cast<double>(bt) / static_cast<double>(bc) * 1000.0 / static_cast<double>(g_dlssFreq) : 0;
                            Log("SPLIT ms: after DLSS, at output size %.2f; before right's DLSS, its scene plus left's after DLSS %.2f; so scene %.2f; DLSS %.2f", post, between, between - post, ms[2]);
                        }
                        Log("PERF GPU ms: DLSS game's view %.2f, left %.2f, right %.2f; right eye whole %.2f; mod's copies %.2f; between frame ends %.2f", ms[0], ms[1], ms[2], spanMs, copyMs, betweenMs);
                    }
                    {
                        double busyMs = 0, spanMs = 0;
                        uint64_t submits = 0;
                        CaptureGpuBusy(&busyMs, &spanMs, &submits);
                        const uint64_t fr = n;
                        if (fr && submits) Log("GPUBUSY per game frame: busy %.2f ms, span %.2f ms, %.1f submissions; all of this queue, mod's included, not the compositor", busyMs / fr, spanMs / fr, static_cast<double>(submits) / fr);
                    }
                    LogFocusStats();
                    LogMemory();
                    LogHeaps(static_cast<double>(n));
                    LogThreads();
                    Log("PERF frames %llu, ms per frame: whole %.2f, pacing wait %.2f, all offscreen %.2f, eye submits %.2f, main submit %.2f", static_cast<unsigned long long>(n), g_usFrame.exchange(0) / f, g_usPace.exchange(0) / f, g_usOffscreen.exchange(0) / f, g_usEyeSubmit.exchange(0) / f, g_usMainSubmit.exchange(0) / f);
                    Log("OCCL ms per frame left %.2f right %.2f other %.2f; calls %llu %llu %llu; busy at entry %llu %llu %llu; %s",
                        g_usOccl[0].exchange(0) / f, g_usOccl[1].exchange(0) / f, g_usOccl[2].exchange(0) / f,
                        (unsigned long long)g_occlCalls[0].exchange(0), (unsigned long long)g_occlCalls[1].exchange(0), (unsigned long long)g_occlCalls[2].exchange(0),
                        (unsigned long long)g_occlBusy[0].exchange(0), (unsigned long long)g_occlBusy[1].exchange(0), (unsigned long long)g_occlBusy[2].exchange(0),
                        g_occlSkip.load() == 2 ? "skip all" : g_occlSkip.load() == 1 ? "skip game's view" : "game's wait");
                    if (g_queryMode.load() == 1) Log("QUERIES deferred: read late %llu, dropped %llu, waiting now %llu", (unsigned long long)g_deferLate.exchange(0), (unsigned long long)g_deferDropped.exchange(0), (unsigned long long)g_deferPending.load());
                    Log("QUERIES ms per frame %.2f, calls %llu, items %llu, not ready %llu, mode %s", g_usFinalize.exchange(0) / f, static_cast<unsigned long long>(g_finalizeCalls.exchange(0)), static_cast<unsigned long long>(g_finalizeItems.exchange(0)), static_cast<unsigned long long>(g_finalizeNotReady.exchange(0)), g_queryNoSpin.load() ? "ask once" : "game's wait");
                }
            }
        }
        if (g_labProbes && now - lastView >= 5000) {
            lastView = now;
            LogView();
        }
    }
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD why, LPVOID) {
    if (why != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(inst);
    g_start = GetTickCount64();

    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring realPath = std::wstring(sys) + L"\\winhttp.dll";
    HMODULE real = LoadLibraryExW(realPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (real) {
        for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); ++i) g_realWinhttp[i] = GetProcAddress(real, kNames[i]);
    }

    // crs-handler.exe and crs-video.exe sit in the same folder and load this proxy too. They only get the forwarding.
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* exeName = wcsrchr(exe, L'\\');
    if (!exeName || _wcsicmp(exeName + 1, L"RiftApart.exe") != 0) return TRUE;

    wchar_t path[MAX_PATH];
    GetModuleFileNameW(inst, path, MAX_PATH);
    g_dir = path;
    g_dir.resize(g_dir.find_last_of(L'\\') + 1);
    KeepLogHistory();
    g_log = _wfopen((g_dir + L"RiftApartVR.log").c_str(), L"w");
    g_base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    SYSTEMTIME st;
    GetLocalTime(&st);
    Log("RiftApartVR " MOD_VERSION " (build %d) loaded at %02d:%02d:%02d.%03d, real winhttp %p", BUILD_NUMBER, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, real);

    if (HANDLE t = CreateThread(nullptr, 0, ProbeThread, nullptr, 0, nullptr)) CloseHandle(t);
    return TRUE;
}
