#include <windows.h>
#include <intrin.h>
#include <tlhelp32.h>

#pragma intrinsic(_ReturnAddress)

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <deque>
#include <vector>

#include "MinHook.h"

namespace {

// ---------------------------------------------------------------------------
// Verified x64 ABI Constants (Batman: Arkham Knight 1.6.2.0)
// ---------------------------------------------------------------------------
constexpr size_t kPxSceneDescCopySize = 0xE0; // 0x00..0xDC verified in PhysX3_x64 0x180091820..0x180092F88
constexpr size_t kPxSceneDescCpuDispatcherOffset = 0x90;
constexpr size_t kPxSceneDescGpuDispatcherOffset = 0x98;
constexpr uint32_t kPxPhysicsCreateSceneSlot = 22; // +0xB0 verified in NpPhysics 0x18027DD90 & BatmanAK 0x14089B3A4

constexpr size_t kNxApexSceneDescCopySize = 0x20; // 0x00..0x1F verified in ApexFramework 0x18001EED0..0x18001F408 & BatmanAK 0x1406C5805
constexpr size_t kNxApexSceneDescUseGpuOffset = 0x1B; // copied to [ApexScene + 0x212] at 0x18001F240
constexpr uint32_t kNxApexSDKCreateSceneSlot = 1; // +0x08 verified in ApexSDK 0x1800E2450

constexpr uintptr_t kPhysX3GpuCcMajorJmpRva = 0x6DE3E; // 0F 8F E0 01 00 00 (jg 0x18006E024)
constexpr uintptr_t kPhysX3GpuCcMinorJmpRva = 0x6DE4A; // 0F 8F D4 01 00 00 (jg 0x18006E024)

constexpr int kCuDeviceAttrCcMajor = 75; // 0x4B
constexpr int kCuDeviceAttrCcMinor = 76; // 0x4C
constexpr int kCudaSuccess = 0;

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
struct Config {
    uint32_t workerThreads = 0;
    bool clampCudaComputeCapability = true;
    bool forceNoInterop = true;
    bool routeZeroPtxApexToCpu = false;
    bool allowPhysX3GpuDispatcher = true;
    bool enableLog = true;
    bool appendLog = false;
    bool profileApexTasks = false;
    bool hookApexRenderDiag = false;
    bool isolateNullAndDefaultStreams = false;
    bool stageUnpinnedHtoDAsync = true;
    bool deferFlexGpuFree = false;
    bool fixZludaCtxStackLeak = true;
    bool syncBeforeFlexCollisionUpdate = false;
    bool serializeHipSubmissions = false;
    bool cudaFlightRecorder = true;
};

Config g_cfg{};
HMODULE g_hSelf = nullptr;
wchar_t g_exeDir[MAX_PATH]{};
wchar_t g_selfDir[MAX_PATH]{};

// ---------------------------------------------------------------------------
// Thread-Safe Win32 Logger (Zero CRT file dependencies / loader-lock safe)
// ---------------------------------------------------------------------------
SRWLOCK g_logLock = SRWLOCK_INIT;
HANDLE g_logFile = INVALID_HANDLE_VALUE;
bool g_logInitTried = false;

void GetDirFromModule(HMODULE hMod, wchar_t* outBuf, size_t cchMax) {
    DWORD len = GetModuleFileNameW(hMod, outBuf, static_cast<DWORD>(cchMax));
    if (len == 0 || len >= cchMax) {
        outBuf[0] = L'\0';
        return;
    }
    for (DWORD i = len; i > 0; --i) {
        if (outBuf[i - 1] == L'\\' || outBuf[i - 1] == L'/') {
            outBuf[i - 1] = L'\0';
            return;
        }
    }
    outBuf[0] = L'\0';
}

void RedactUserPathsA(char* buf, size_t bufSize) {
    if (buf == nullptr || bufSize == 0) {
        return;
    }
    auto toLowerAscii = [](char c) -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    auto ciStartsWith = [&](const char* s, const char* pat, size_t patLen) -> bool {
        for (size_t i = 0; i < patLen; ++i) {
            if (s[i] == '\0' || toLowerAscii(s[i]) != toLowerAscii(pat[i])) {
                return false;
            }
        }
        return true;
    };
    auto replaceSpan = [&](size_t pos, size_t oldLen, const char* rep, size_t repLen) {
        const size_t curLen = std::strlen(buf);
        if (pos + oldLen > curLen) {
            return;
        }
        const size_t tailLen = curLen - (pos + oldLen);
        if (pos + repLen + tailLen >= bufSize) {
            const size_t maxTail = (bufSize > pos + repLen + 1) ? (bufSize - pos - repLen - 1) : 0;
            if (maxTail > 0) {
                std::memmove(buf + pos + repLen, buf + pos + oldLen, maxTail);
            }
            if (pos + repLen < bufSize) {
                std::memcpy(buf + pos, rep, repLen);
                buf[pos + repLen + maxTail] = '\0';
            } else {
                buf[bufSize - 1] = '\0';
            }
            return;
        }
        std::memmove(buf + pos + repLen, buf + pos + oldLen, tailLen + 1);
        std::memcpy(buf + pos, rep, repLen);
    };

    static char s_userProfile[MAX_PATH]{};
    static size_t s_userProfileLen = 0;
    static bool s_userProfileInit = false;
    if (!s_userProfileInit) {
        s_userProfileInit = true;
        const DWORD n = GetEnvironmentVariableA("USERPROFILE", s_userProfile, static_cast<DWORD>(sizeof(s_userProfile)));
        if (n > 0 && n < sizeof(s_userProfile)) {
            s_userProfileLen = static_cast<size_t>(n);
        } else {
            s_userProfile[0] = '\0';
            s_userProfileLen = 0;
        }
    }

    constexpr char kUserTag[] = "<USER>";
    constexpr size_t kUserTagLen = 6;

    if (s_userProfileLen > 0) {
        for (size_t i = 0; buf[i] != '\0'; ) {
            if (ciStartsWith(buf + i, s_userProfile, s_userProfileLen)) {
                replaceSpan(i, s_userProfileLen, kUserTag, kUserTagLen);
                i += kUserTagLen;
            } else {
                ++i;
            }
        }
    }

    constexpr char kUsersSeg[] = ":\\Users\\";
    constexpr size_t kUsersSegLen = 8;
    for (size_t i = 0; buf[i] != '\0'; ) {
        if (i > 0 && ciStartsWith(buf + i, kUsersSeg, kUsersSegLen)) {
            const size_t segStart = i + kUsersSegLen;
            size_t segEnd = segStart;
            while (buf[segEnd] != '\0' && buf[segEnd] != '\\' && buf[segEnd] != '/' &&
                   buf[segEnd] != ' ' && buf[segEnd] != '"' && buf[segEnd] != '\'' &&
                   buf[segEnd] != ')' && buf[segEnd] != ']' && buf[segEnd] != ',') {
                ++segEnd;
            }
            if (segEnd > segStart) {
                replaceSpan(segStart, segEnd - segStart, kUserTag, kUserTagLen);
                i = segStart + kUserTagLen;
                continue;
            }
        }
        ++i;
    }
}

void LogLine(const char* fmt, ...) {
    if (!g_cfg.enableLog) {
        return;
    }

    char msgBuf[1024];
    va_list args;
    va_start(args, fmt);
    const int msgLen = std::vsnprintf(msgBuf, sizeof(msgBuf), fmt, args);
    va_end(args);
    if (msgLen <= 0) {
        return;
    }
    RedactUserPathsA(msgBuf, sizeof(msgBuf));

    SYSTEMTIME st{};
    GetLocalTime(&st);
    const DWORD tid = GetCurrentThreadId();

    char lineBuf[1200];
    const int totalLen = std::snprintf(
        lineBuf,
        sizeof(lineBuf),
        "[%02u:%02u:%02u.%03u] [tid=%lu] %s\r\n",
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond),
        static_cast<unsigned>(st.wMilliseconds),
        static_cast<unsigned long>(tid),
        msgBuf);
    if (totalLen <= 0) {
        return;
    }

    AcquireSRWLockExclusive(&g_logLock);
    if (!g_logInitTried) {
        g_logInitTried = true;
        auto tryOpenLogInDir = [&](const wchar_t* dir) -> HANDLE {
            if (dir == nullptr || dir[0] == L'\0') {
                return INVALID_HANDLE_VALUE;
            }
            wchar_t logPath[MAX_PATH]{};
            std::swprintf(logPath, MAX_PATH, L"%s\\ArkhamKnightPhysXUnlock.log", dir);
            const DWORD disposition = g_cfg.appendLog ? OPEN_ALWAYS : CREATE_ALWAYS;
            HANDLE h = CreateFileW(
                logPath,
                GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr,
                disposition,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (h != INVALID_HANDLE_VALUE && g_cfg.appendLog) {
                LARGE_INTEGER zero{};
                SetFilePointerEx(h, zero, nullptr, FILE_END);
            }
            return h;
        };
        wchar_t envDir[MAX_PATH]{};
        const DWORD envLen = GetEnvironmentVariableW(L"AK_PHYSX_LOG_DIR", envDir, MAX_PATH);
        if (envLen > 0 && envLen < MAX_PATH) {
            g_logFile = tryOpenLogInDir(envDir);
        }
        if (g_logFile == INVALID_HANDLE_VALUE) {
            g_logFile = tryOpenLogInDir(g_exeDir);
        }
        if (g_logFile == INVALID_HANDLE_VALUE && g_selfDir[0] != L'\0') {
            g_logFile = tryOpenLogInDir(g_selfDir);
        }
    }
    if (g_logFile != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(g_logFile, lineBuf, static_cast<DWORD>(totalLen), &written, nullptr);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

void FlushLog() {
    AcquireSRWLockExclusive(&g_logLock);
    if (g_logFile != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_logFile);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

void CloseLog() {
    AcquireSRWLockExclusive(&g_logLock);
    if (g_logFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_logFile);
        g_logFile = INVALID_HANDLE_VALUE;
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

// ---------------------------------------------------------------------------
// Minimal Dependency-Free INI Parser
// ---------------------------------------------------------------------------
bool FileExistsW(const wchar_t* path) {
    const DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

void TrimAscii(char*& start, char*& end) {
    while (start < end && (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n')) {
        ++start;
    }
    while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
        --end;
    }
}

bool EqualsIgnoreCaseAscii(const char* a, size_t aLen, const char* b) {
    const size_t bLen = std::strlen(b);
    if (aLen != bLen) {
        return false;
    }
    for (size_t i = 0; i < aLen; ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb + ('a' - 'A'));
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

void LoadConfig() {
    wchar_t candidates[3][MAX_PATH]{};
    if (g_selfDir[0] != L'\0') {
        std::swprintf(candidates[0], MAX_PATH, L"%s\\ArkhamKnightPhysXUnlock.ini", g_selfDir);
    }
    if (g_exeDir[0] != L'\0') {
        std::swprintf(candidates[1], MAX_PATH, L"%s\\plugins\\ArkhamKnightPhysXUnlock.ini", g_exeDir);
        std::swprintf(candidates[2], MAX_PATH, L"%s\\ArkhamKnightPhysXUnlock.ini", g_exeDir);
    }

    const wchar_t* chosenPath = nullptr;
    for (const auto& c : candidates) {
        if (c[0] != L'\0' && FileExistsW(c)) {
            chosenPath = c;
            break;
        }
    }

    if (chosenPath != nullptr) {
        HANDLE hFile = CreateFileW(chosenPath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER fileSize{};
            if (GetFileSizeEx(hFile, &fileSize) && fileSize.QuadPart > 0 && fileSize.QuadPart <= 65536) {
                std::vector<char> buf(static_cast<size_t>(fileSize.QuadPart) + 1, '\0');
                DWORD bytesRead = 0;
                if (ReadFile(hFile, buf.data(), static_cast<DWORD>(fileSize.QuadPart), &bytesRead, nullptr)) {
                    bool inTargetSection = true; // default allow if no section header precedes
                    char* p = buf.data();
                    char* const endAll = buf.data() + bytesRead;
                    while (p < endAll) {
                        char* lineStart = p;
                        while (p < endAll && *p != '\n') {
                            ++p;
                        }
                        char* lineEnd = p;
                        if (p < endAll && *p == '\n') {
                            ++p;
                        }
                        TrimAscii(lineStart, lineEnd);
                        if (lineStart >= lineEnd || *lineStart == ';' || *lineStart == '#') {
                            continue;
                        }
                        if (*lineStart == '[' && lineEnd[-1] == ']') {
                            char* secStart = lineStart + 1;
                            char* secEnd = lineEnd - 1;
                            TrimAscii(secStart, secEnd);
                            inTargetSection = EqualsIgnoreCaseAscii(secStart, static_cast<size_t>(secEnd - secStart), "ArkhamKnightPhysXUnlock");
                            continue;
                        }
                        if (!inTargetSection) {
                            continue;
                        }
                        char* eq = nullptr;
                        for (char* c = lineStart; c < lineEnd; ++c) {
                            if (*c == '=') {
                                eq = c;
                                break;
                            }
                        }
                        if (eq == nullptr) {
                            continue;
                        }
                        char* kStart = lineStart;
                        char* kEnd = eq;
                        char* vStart = eq + 1;
                        char* vEnd = lineEnd;
                        TrimAscii(kStart, kEnd);
                        TrimAscii(vStart, vEnd);
                        *vEnd = '\0';
                        const int val = std::atoi(vStart);
                        const size_t kLen = static_cast<size_t>(kEnd - kStart);
                        if (EqualsIgnoreCaseAscii(kStart, kLen, "WorkerThreads")) {
                            g_cfg.workerThreads = (val > 0) ? static_cast<uint32_t>(val) : 0u;
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "ClampCudaComputeCapability")) {
                            g_cfg.clampCudaComputeCapability = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "ForceNoInterop")) {
                            g_cfg.forceNoInterop = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "RouteZeroPtxApexToCpu")) {
                            g_cfg.routeZeroPtxApexToCpu = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "AllowPhysX3GpuDispatcher")) {
                            g_cfg.allowPhysX3GpuDispatcher = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "EnableLog")) {
                            g_cfg.enableLog = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "AppendLog")) {
                            g_cfg.appendLog = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "ProfileApexTasks")) {
                            g_cfg.profileApexTasks = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "HookApexRenderDiag")) {
                            g_cfg.hookApexRenderDiag = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "IsolateNullAndDefaultStreams")) {
                            g_cfg.isolateNullAndDefaultStreams = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "StageUnpinnedHtoDAsync")) {
                            g_cfg.stageUnpinnedHtoDAsync = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "DeferFlexGpuFree")) {
                            g_cfg.deferFlexGpuFree = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "FixZludaCtxStackLeak")) {
                            g_cfg.fixZludaCtxStackLeak = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "SyncBeforeFlexCollisionUpdate")) {
                            g_cfg.syncBeforeFlexCollisionUpdate = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "SerializeHipSubmissions")) {
                            g_cfg.serializeHipSubmissions = (val != 0);
                        } else if (EqualsIgnoreCaseAscii(kStart, kLen, "CudaFlightRecorder")) {
                            g_cfg.cudaFlightRecorder = (val != 0);
                        }
                    }
                }
            }
            CloseHandle(hFile);
        }
    }

    if (g_cfg.workerThreads == 0) {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        const uint32_t hw = static_cast<uint32_t>(si.dwNumberOfProcessors);
        const uint32_t desired = (hw >= 2) ? (hw - 2) : 8u;
        g_cfg.workerThreads = std::clamp<uint32_t>(desired, 8u, 24u);
    } else {
        g_cfg.workerThreads = std::clamp<uint32_t>(g_cfg.workerThreads, 1u, 64u);
    }
}

// ---------------------------------------------------------------------------
// Diagnostic: loaded-module inventory (system vs game-local APEX/PhysX/ZLUDA)
// ---------------------------------------------------------------------------
bool WideContainsIgnoreCase(const wchar_t* haystack, const wchar_t* needle) {
    if (haystack == nullptr || needle == nullptr) {
        return false;
    }
    const size_t nLen = std::wcslen(needle);
    if (nLen == 0) {
        return true;
    }
    for (const wchar_t* h = haystack; *h != L'\0'; ++h) {
        size_t i = 0;
        for (; i < nLen && h[i] != L'\0'; ++i) {
            wchar_t a = h[i];
            wchar_t b = needle[i];
            if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a + (L'a' - L'A'));
            if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b + (L'a' - L'A'));
            if (a != b) {
                break;
            }
        }
        if (i == nLen) {
            return true;
        }
    }
    return false;
}

bool IsInterestingModuleName(const wchar_t* moduleName) {
    static const wchar_t* const kTokens[] = {
        L"apex", L"physx", L"nvcuda", L"nvapi", L"gfsdk", L"d3d11", L"dxgi",
        L"batmanak", L"dinput8", L"zluda", L"cudart",
    };
    for (const wchar_t* token : kTokens) {
        if (WideContainsIgnoreCase(moduleName, token)) {
            return true;
        }
    }
    return false;
}

void LogLoadedModules(const char* when) {
    if (!g_cfg.enableLog) {
        return;
    }
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) {
        LogLine("MODLIST(%s): CreateToolhelp32Snapshot failed err=%lu", when, static_cast<unsigned long>(GetLastError()));
        return;
    }
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    uint32_t total = 0;
    uint32_t listed = 0;
    if (Module32FirstW(snap, &me)) {
        do {
            ++total;
            if (IsInterestingModuleName(me.szModule)) {
                ++listed;
                LogLine("MODULE(%s): %ls base=%p size=0x%lX path=%ls",
                        when,
                        me.szModule,
                        static_cast<void*>(me.modBaseAddr),
                        static_cast<unsigned long>(me.modBaseSize),
                        me.szExePath);
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    LogLine("MODLIST(%s): %u modules loaded, %u relevant APEX/PhysX/CUDA/D3D11/loader modules listed.",
            when, total, listed);
}

// ---------------------------------------------------------------------------
// Optional APEX / TurbulenceFS / game render-path probe (HookApexRenderDiag=1)
// Read-only logging detours, default off. They answer whether the CPU-routed
// stack actually constructs IOFX CPU scene/render volumes/actors, whether it
// calls IOFX render-resource preparation, which TurbulenceFS scene (CPU vs
// GPU) is constructed, whether the game's APEX render sync / renderable loop /
// VTF sprite bind-apply run, and the UEngine::PhysXLevel bits (bit 0 smoke,
// bit 1 PhysX debris, bit 2 FleX; = 7 in the live config).
//
// Targets are the game-local builds verified on 2026-12-27:
//   APEX_Particles_x64.dll  1.3.1.3  SizeOfImage 0x895000  file  8347536
//   APEX_TurbulenceFS_x64.dll 1.3.1.3 SizeOfImage 0x444000 file  4233104
//   ApexFramework_x64.dll   1.3.1.3  SizeOfImage 0x12E000  file  1205136
//   BatmanAK.exe                       SizeOfImage 0x4398000 file 54632960
// The two APEX modules also have a profile for the official PhysX System
// Software 9.23.1019 system builds (needed after installing PhysX 9.23.1019):
//   APEX_Particles_x64.dll  1.3.1.5  SizeOfImage 0xB35000  file 11107368
//   APEX_TurbulenceFS_x64.dll 1.3.1.5 SizeOfImage 0x4C8000 file  4775464
// ApexFramework_x64.dll stays game-local 1.3.1.3 (9.23 does not ship it) and
// BatmanAK.exe is unchanged. The profile is selected automatically from the
// loaded module's PE image size + file size; unknown builds are skipped.
// Every target is installed only after module identity (image+file size) and
// an 8-byte prologue signature check.
// ---------------------------------------------------------------------------
enum RenderDiagId {
    kRdIofxSceneCpu = 0,
    kRdIofxSceneGpu,
    kRdIofxManagerCtor,
    kRdIofxActorCpuCtor,
    kRdApexRenderVolumeCtor,
    kRdAddIofxActor,
    kRdIofxManagerPrepare,
    kRdIofxCpuSceneVt80,
    kRdIofxGpuSceneVt80,
    kRdApexRenderVolumeUpdate,
    kRdApexRenderVolumeDispatch,
    kRdBasicIosSceneCpuCtor,
    kRdBasicIosSceneGpuCtor,
    kRdTurbSceneCpuCtor,
    kRdTurbSceneGpuCtor,
    kRdTurbPrepareRenderResources,
    kRdApexSceneCtor,
    kRdRenderSync,
    kRdGameRenderableLoop,
    kRdGameVtfBind,
    kRdGameVtfApply,
    kRenderDiagHookCount
};

// The hooked constructors take more than four arguments (IofxActorCPU::ctor
// reads at least arguments 5-10 from the stack, and the IOFX/BasicIos/
// TurbulenceFS scene constructors read argument 5). The generic detour must
// forward enough stack arguments; 16 is a safe upper bound for these targets.
// Register arguments (rcx/rdx/r8/r9) and xmm0-3 are untouched before the
// original call, so functions with float register arguments keep them too.
using RenderDiagFn = void* (__fastcall*)(void* a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                         uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                                         uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11,
                                         uint64_t a12, uint64_t a13, uint64_t a14, uint64_t a15);

RenderDiagFn g_renderDiagOrig[kRenderDiagHookCount]{};
std::atomic<uint64_t> g_renderDiagCounts[kRenderDiagHookCount]{};
std::atomic<uint32_t> g_renderDiagLastPhysXLevel{0xFFFFFFFFu};
std::atomic<uint32_t> g_renderDiagLastRenderableCount{0};
std::atomic<uint64_t> g_renderDiagLastSummaryTick{0};
thread_local uint32_t t_renderDiagRenderableCount = 0;
thread_local void* t_renderDiagRenderableScene = nullptr;
thread_local void* t_renderDiagRenderableArray = nullptr;

void LogRenderDiagSummary();
void MaybeLogRenderDiagTimedSummary();

uint32_t ReadEnginePhysXLevel() {
    HMODULE hExe = GetModuleHandleW(nullptr);
    if (hExe == nullptr) {
        return 0;
    }
    // BatmanAK.exe: GEngine pointer at RVA 0x311F508; UEngine::PhysXLevel at
    // +0x918. Bits: bit0 turbulence/smoke, bit1 PhysX mesh debris, bit2 FleX.
    // Live config PhysXLevel=7 sets bits 0/1/2; this is a config-derived level,
    // not a hardware capability probe.
    auto* globalSlot = reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(hExe) + 0x311F508);
    void* engine = *globalSlot;
    if (engine == nullptr) {
        return 0;
    }
    return *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(engine) + 0x918);
}

bool ShouldLogRenderDiag(uint64_t calls, uint64_t first, uint64_t every) {
    return calls <= first || (every != 0 && (calls % every) == 0);
}

template <int Id>
void RenderDiagLog(void* result, void* a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    (void)result;
    (void)a0;
    (void)a1;
    (void)a2;
    (void)a3;
    const uint64_t calls = g_renderDiagCounts[Id].fetch_add(1, std::memory_order_relaxed) + 1;

    if constexpr (Id == kRdIofxSceneCpu) {
        if (ShouldLogRenderDiag(calls, 8, 500)) {
            LogLine("RENDERDIAG IofxSceneCPU::ctor calls=%llu this=%p", static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdIofxSceneGpu) {
        if (ShouldLogRenderDiag(calls, 8, 500)) {
            LogLine("RENDERDIAG IofxSceneGPU::ctor calls=%llu this=%p", static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdIofxManagerCtor) {
        if (ShouldLogRenderDiag(calls, 8, 500)) {
            LogLine("RENDERDIAG IofxManager::ctor calls=%llu this=%p", static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdIofxActorCpuCtor) {
        if (ShouldLogRenderDiag(calls, 12, 500)) {
            LogLine("RENDERDIAG IofxActorCPU::ctor calls=%llu this=%p", static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdApexRenderVolumeCtor) {
        if (ShouldLogRenderDiag(calls, 12, 500)) {
            LogLine("RENDERDIAG ApexRenderVolume::ctor calls=%llu this=%p", static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdAddIofxActor) {
        if (ShouldLogRenderDiag(calls, 12, 500)) {
            LogLine("RENDERDIAG ApexRenderVolume::addIofxActor calls=%llu volume=%p actor=%p",
                    static_cast<unsigned long long>(calls),
                    a0,
                    reinterpret_cast<void*>(static_cast<uintptr_t>(a1)));
        }
    } else if constexpr (Id == kRdIofxManagerPrepare) {
        if (ShouldLogRenderDiag(calls, 5, 600)) {
            LogLine("RENDERDIAG IofxManager::prepareRenderResources calls=%llu this=%p",
                    static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdIofxCpuSceneVt80) {
        if (ShouldLogRenderDiag(calls, 5, 600)) {
            LogLine("RENDERDIAG IofxSceneCPU::vt80(render-prep) calls=%llu this=%p",
                    static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdIofxGpuSceneVt80) {
        if (ShouldLogRenderDiag(calls, 5, 600)) {
            LogLine("RENDERDIAG IofxSceneGPU::vt80(render-prep) calls=%llu this=%p",
                    static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdApexRenderVolumeUpdate) {
        if (ShouldLogRenderDiag(calls, 5, 600)) {
            LogLine("RENDERDIAG ApexRenderVolume::vt10(update loop) calls=%llu volume=%p",
                    static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdApexRenderVolumeDispatch) {
        if (ShouldLogRenderDiag(calls, 5, 600)) {
            LogLine("RENDERDIAG ApexRenderVolume::vt18(dispatch loop) calls=%llu volume=%p",
                    static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdBasicIosSceneCpuCtor) {
        if (ShouldLogRenderDiag(calls, 8, 500)) {
            LogLine("RENDERDIAG BasicIosSceneCPU::ctor calls=%llu this=%p", static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdBasicIosSceneGpuCtor) {
        if (ShouldLogRenderDiag(calls, 8, 500)) {
            LogLine("RENDERDIAG BasicIosSceneGPU::ctor calls=%llu this=%p", static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdTurbSceneCpuCtor) {
        if (ShouldLogRenderDiag(calls, 8, 500)) {
            LogLine("RENDERDIAG TurbulenceFSSceneCPU::ctor calls=%llu this=%p", static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdTurbSceneGpuCtor) {
        if (ShouldLogRenderDiag(calls, 8, 500)) {
            LogLine("RENDERDIAG TurbulenceFSSceneGPU::ctor calls=%llu this=%p", static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdTurbPrepareRenderResources) {
        if (ShouldLogRenderDiag(calls, 5, 600)) {
            LogLine("RENDERDIAG TurbulenceFSActor::prepareRenderResources calls=%llu this=%p",
                    static_cast<unsigned long long>(calls), a0);
        }
    } else if constexpr (Id == kRdApexSceneCtor) {
        const uint8_t descUseGpu = (a1 != 0) ? *reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(a1) + 0x1B) : 0xFFu;
        const uint8_t sceneUseGpu = (a0 != nullptr) ? *(static_cast<const uint8_t*>(a0) + 0x212) : 0xFFu;
        LogLine("RENDERDIAG ApexScene::ctor calls=%llu this=%p desc=%p descUseGpu(+0x1B)=%u sceneUseGpu(+0x212)=%u",
                static_cast<unsigned long long>(calls),
                a0,
                reinterpret_cast<void*>(static_cast<uintptr_t>(a1)),
                static_cast<unsigned>(descUseGpu),
                static_cast<unsigned>(sceneUseGpu));
    } else if constexpr (Id == kRdRenderSync) {
        const uint32_t bits = ReadEnginePhysXLevel();
        const uint32_t prevBits = g_renderDiagLastPhysXLevel.exchange(bits, std::memory_order_relaxed);
        if (calls <= 5 || bits != prevBits || (calls % 600) == 0) {
            LogLine("RENDERDIAG ApexSceneRenderSync calls=%llu PhysXLevel(+0x918)=0x%X turbulence(bit0)=%u physxDebris(bit1)=%u flex(bit2)=%u",
                    static_cast<unsigned long long>(calls),
                    static_cast<unsigned>(bits),
                    static_cast<unsigned>(bits & 1u),
                    static_cast<unsigned>((bits >> 1) & 1u),
                    static_cast<unsigned>((bits >> 2) & 1u));
        }
        if (!g_cfg.profileApexTasks) {
            MaybeLogRenderDiagTimedSummary();
        }
    } else if constexpr (Id == kRdGameRenderableLoop) {
        if (ShouldLogRenderDiag(calls, 8, 600)) {
            LogLine("RENDERDIAG Game ApexRenderableLoop entry calls=%llu this=%p scene=%p renderables=%p renderableCount=%u",
                    static_cast<unsigned long long>(calls),
                    a0,
                    t_renderDiagRenderableScene,
                    t_renderDiagRenderableArray,
                    static_cast<unsigned>(t_renderDiagRenderableCount));
        }
    } else if constexpr (Id == kRdGameVtfBind) {
        if (ShouldLogRenderDiag(calls, 8, 600)) {
            LogLine("RENDERDIAG Game ApexSpriteVTF bind calls=%llu this=%p arg1=%p",
                    static_cast<unsigned long long>(calls),
                    a0,
                    reinterpret_cast<void*>(static_cast<uintptr_t>(a1)));
        }
    } else if constexpr (Id == kRdGameVtfApply) {
        if (ShouldLogRenderDiag(calls, 8, 600)) {
            LogLine("RENDERDIAG Game ApexSpriteVTF apply calls=%llu this=%p arg1=%p",
                    static_cast<unsigned long long>(calls),
                    a0,
                    reinterpret_cast<void*>(static_cast<uintptr_t>(a1)));
        }
    }
}

template <int Id>
void* __fastcall RenderDiagDetour(void* a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                  uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                                  uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11,
                                  uint64_t a12, uint64_t a13, uint64_t a14, uint64_t a15) {
    if constexpr (Id == kRdGameRenderableLoop) {
        // Capture the renderable count before the loop runs: this+0x1C is the
        // scene/command data pointer, count at +0xA4, array at +0x9C
        // (verified in the prologue/loop at 0x1406C90E0).
        t_renderDiagRenderableScene = nullptr;
        t_renderDiagRenderableArray = nullptr;
        t_renderDiagRenderableCount = 0;
        if (a0 != nullptr) {
            void* scene = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(a0) + 0x1C);
            t_renderDiagRenderableScene = scene;
            if (scene != nullptr) {
                t_renderDiagRenderableArray = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(scene) + 0x9C);
                t_renderDiagRenderableCount = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(scene) + 0xA4);
                g_renderDiagLastRenderableCount.store(t_renderDiagRenderableCount, std::memory_order_relaxed);
            }
        }
    }
    RenderDiagFn orig = g_renderDiagOrig[Id];
    void* result = orig(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15);
    RenderDiagLog<Id>(result, a0, a1, a2, a3);
    return result;
}

RenderDiagFn GetRenderDiagDetour(int id) {
    switch (id) {
    case kRdIofxSceneCpu: return &RenderDiagDetour<kRdIofxSceneCpu>;
    case kRdIofxSceneGpu: return &RenderDiagDetour<kRdIofxSceneGpu>;
    case kRdIofxManagerCtor: return &RenderDiagDetour<kRdIofxManagerCtor>;
    case kRdIofxActorCpuCtor: return &RenderDiagDetour<kRdIofxActorCpuCtor>;
    case kRdApexRenderVolumeCtor: return &RenderDiagDetour<kRdApexRenderVolumeCtor>;
    case kRdAddIofxActor: return &RenderDiagDetour<kRdAddIofxActor>;
    case kRdIofxManagerPrepare: return &RenderDiagDetour<kRdIofxManagerPrepare>;
    case kRdIofxCpuSceneVt80: return &RenderDiagDetour<kRdIofxCpuSceneVt80>;
    case kRdIofxGpuSceneVt80: return &RenderDiagDetour<kRdIofxGpuSceneVt80>;
    case kRdApexRenderVolumeUpdate: return &RenderDiagDetour<kRdApexRenderVolumeUpdate>;
    case kRdApexRenderVolumeDispatch: return &RenderDiagDetour<kRdApexRenderVolumeDispatch>;
    case kRdBasicIosSceneCpuCtor: return &RenderDiagDetour<kRdBasicIosSceneCpuCtor>;
    case kRdBasicIosSceneGpuCtor: return &RenderDiagDetour<kRdBasicIosSceneGpuCtor>;
    case kRdTurbSceneCpuCtor: return &RenderDiagDetour<kRdTurbSceneCpuCtor>;
    case kRdTurbSceneGpuCtor: return &RenderDiagDetour<kRdTurbSceneGpuCtor>;
    case kRdTurbPrepareRenderResources: return &RenderDiagDetour<kRdTurbPrepareRenderResources>;
    case kRdApexSceneCtor: return &RenderDiagDetour<kRdApexSceneCtor>;
    case kRdRenderSync: return &RenderDiagDetour<kRdRenderSync>;
    case kRdGameRenderableLoop: return &RenderDiagDetour<kRdGameRenderableLoop>;
    case kRdGameVtfBind: return &RenderDiagDetour<kRdGameVtfBind>;
    case kRdGameVtfApply: return &RenderDiagDetour<kRdGameVtfApply>;
    default: return nullptr;
    }
}

void LogRenderDiagSummary() {
    if (!g_cfg.hookApexRenderDiag) {
        return;
    }
    const uint64_t iofxCpu = g_renderDiagCounts[kRdIofxSceneCpu].load(std::memory_order_relaxed);
    const uint64_t iofxGpu = g_renderDiagCounts[kRdIofxSceneGpu].load(std::memory_order_relaxed);
    const uint64_t mgrCtor = g_renderDiagCounts[kRdIofxManagerCtor].load(std::memory_order_relaxed);
    const uint64_t actorCpu = g_renderDiagCounts[kRdIofxActorCpuCtor].load(std::memory_order_relaxed);
    const uint64_t volumeCtor = g_renderDiagCounts[kRdApexRenderVolumeCtor].load(std::memory_order_relaxed);
    const uint64_t addActor = g_renderDiagCounts[kRdAddIofxActor].load(std::memory_order_relaxed);
    const uint64_t mgrPrep = g_renderDiagCounts[kRdIofxManagerPrepare].load(std::memory_order_relaxed);
    const uint64_t iofxCpuVt80 = g_renderDiagCounts[kRdIofxCpuSceneVt80].load(std::memory_order_relaxed);
    const uint64_t iofxGpuVt80 = g_renderDiagCounts[kRdIofxGpuSceneVt80].load(std::memory_order_relaxed);
    const uint64_t volUpdate = g_renderDiagCounts[kRdApexRenderVolumeUpdate].load(std::memory_order_relaxed);
    const uint64_t volDispatch = g_renderDiagCounts[kRdApexRenderVolumeDispatch].load(std::memory_order_relaxed);
    const uint64_t basicCpu = g_renderDiagCounts[kRdBasicIosSceneCpuCtor].load(std::memory_order_relaxed);
    const uint64_t basicGpu = g_renderDiagCounts[kRdBasicIosSceneGpuCtor].load(std::memory_order_relaxed);
    const uint64_t turbCpu = g_renderDiagCounts[kRdTurbSceneCpuCtor].load(std::memory_order_relaxed);
    const uint64_t turbGpu = g_renderDiagCounts[kRdTurbSceneGpuCtor].load(std::memory_order_relaxed);
    const uint64_t turbPrep = g_renderDiagCounts[kRdTurbPrepareRenderResources].load(std::memory_order_relaxed);
    const uint64_t apexScene = g_renderDiagCounts[kRdApexSceneCtor].load(std::memory_order_relaxed);
    const uint64_t renderSync = g_renderDiagCounts[kRdRenderSync].load(std::memory_order_relaxed);
    const uint64_t renderableLoop = g_renderDiagCounts[kRdGameRenderableLoop].load(std::memory_order_relaxed);
    const uint64_t vtfBind = g_renderDiagCounts[kRdGameVtfBind].load(std::memory_order_relaxed);
    const uint64_t vtfApply = g_renderDiagCounts[kRdGameVtfApply].load(std::memory_order_relaxed);
    LogLine("RENDERDIAG SUMMARY counts: IofxSceneCPU=%llu IofxSceneGPU=%llu IofxMgrCtor=%llu IofxActorCPU=%llu RenderVolCtor=%llu addIofxActor=%llu IofxMgrPrepare=%llu IofxCPUSceneVt80=%llu IofxGPUSceneVt80=%llu VolUpdate=%llu VolDispatch=%llu BasicIosCPU=%llu BasicIosGPU=%llu TurbCPU=%llu TurbGPU=%llu TurbPrepare=%llu ApexScene=%llu RenderSync=%llu GameRenderableLoop=%llu VtfBind=%llu VtfApply=%llu lastRenderableCount=%u",
            static_cast<unsigned long long>(iofxCpu),
            static_cast<unsigned long long>(iofxGpu),
            static_cast<unsigned long long>(mgrCtor),
            static_cast<unsigned long long>(actorCpu),
            static_cast<unsigned long long>(volumeCtor),
            static_cast<unsigned long long>(addActor),
            static_cast<unsigned long long>(mgrPrep),
            static_cast<unsigned long long>(iofxCpuVt80),
            static_cast<unsigned long long>(iofxGpuVt80),
            static_cast<unsigned long long>(volUpdate),
            static_cast<unsigned long long>(volDispatch),
            static_cast<unsigned long long>(basicCpu),
            static_cast<unsigned long long>(basicGpu),
            static_cast<unsigned long long>(turbCpu),
            static_cast<unsigned long long>(turbGpu),
            static_cast<unsigned long long>(turbPrep),
            static_cast<unsigned long long>(apexScene),
            static_cast<unsigned long long>(renderSync),
            static_cast<unsigned long long>(renderableLoop),
            static_cast<unsigned long long>(vtfBind),
            static_cast<unsigned long long>(vtfApply),
            static_cast<unsigned>(g_renderDiagLastRenderableCount.load(std::memory_order_relaxed)));
    const uint32_t bits = g_renderDiagLastPhysXLevel.load(std::memory_order_relaxed);
    if (bits != 0xFFFFFFFFu) {
        LogLine("RENDERDIAG SUMMARY PhysXLevel(+0x918)=0x%X turbulence(bit0)=%u physxDebris(bit1)=%u flex(bit2)=%u",
                static_cast<unsigned>(bits),
                static_cast<unsigned>(bits & 1u),
                static_cast<unsigned>((bits >> 1) & 1u),
                static_cast<unsigned>((bits >> 2) & 1u));
    }
}

void MaybeLogRenderDiagTimedSummary() {
    const uint64_t now = GetTickCount64();
    uint64_t last = g_renderDiagLastSummaryTick.load(std::memory_order_relaxed);
    if (last == 0) {
        if (g_renderDiagLastSummaryTick.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
            return;
        }
    }
    if (now >= last + 15000ULL &&
        g_renderDiagLastSummaryTick.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
        LogRenderDiagSummary();
    }
}

struct RenderDiagTarget {
    uint32_t rva;
    RenderDiagId id;
    const char* label;
    const uint8_t* prologue;
    size_t prologueLen;
};

constexpr uint8_t kProIofxSceneCpu[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B};
constexpr uint8_t kProIofxSceneGpu[8] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x4C, 0x89, 0x44};
constexpr uint8_t kProIofxManagerCtor[8] = {0x4C, 0x89, 0x44, 0x24, 0x18, 0x53, 0x55, 0x56};
constexpr uint8_t kProIofxActorCpuCtor[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B};
constexpr uint8_t kProApexRenderVolumeCtor[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B};
constexpr uint8_t kProAddIofxActor[8] = {0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83};
constexpr uint8_t kProIofxManagerPrepare[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x83, 0xB9};
constexpr uint8_t kProIofxCpuSceneVt80[8] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74};
constexpr uint8_t kProIofxGpuSceneVt80[8] = {0x40, 0x53, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC};
constexpr uint8_t kProApexRenderVolumeUpdate[8] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C};
constexpr uint8_t kProApexRenderVolumeDispatch[8] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x56, 0x48, 0x83};
constexpr uint8_t kProBasicIosCpuCtor[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B};
constexpr uint8_t kProBasicIosGpuCtor[8] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C};
constexpr uint8_t kProTurbCpuCtor[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B};
constexpr uint8_t kProTurbGpuCtor[8] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C};
constexpr uint8_t kProTurbPrepare[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x83, 0xB9};
constexpr uint8_t kProApexSceneCtor[8] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C};
constexpr uint8_t kProRenderSync[8] = {0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55};
constexpr uint8_t kProGameRenderableLoop[8] = {0x48, 0x8B, 0xC4, 0x57, 0x41, 0x54, 0x41, 0x55};
constexpr uint8_t kProGameVtfBind[8] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83};
constexpr uint8_t kProGameVtfApply[8] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83};

const RenderDiagTarget kParticlesRenderDiagTargets[] = {
    {0x1199C0, kRdIofxSceneCpu, "IofxSceneCPU::ctor", kProIofxSceneCpu, sizeof(kProIofxSceneCpu)},
    {0x119A20, kRdIofxSceneGpu, "IofxSceneGPU::ctor", kProIofxSceneGpu, sizeof(kProIofxSceneGpu)},
    {0x126B50, kRdIofxManagerCtor, "IofxManager::ctor", kProIofxManagerCtor, sizeof(kProIofxManagerCtor)},
    {0x1462A0, kRdIofxActorCpuCtor, "IofxActorCPU::ctor", kProIofxActorCpuCtor, sizeof(kProIofxActorCpuCtor)},
    {0x11DC00, kRdApexRenderVolumeCtor, "ApexRenderVolume::ctor", kProApexRenderVolumeCtor, sizeof(kProApexRenderVolumeCtor)},
    {0x11DEA0, kRdAddIofxActor, "ApexRenderVolume::addIofxActor", kProAddIofxActor, sizeof(kProAddIofxActor)},
    {0x124A60, kRdIofxManagerPrepare, "IofxManager::prepareRenderResources", kProIofxManagerPrepare, sizeof(kProIofxManagerPrepare)},
    {0x118E10, kRdIofxCpuSceneVt80, "IofxSceneCPU::vt80 render-prep", kProIofxCpuSceneVt80, sizeof(kProIofxCpuSceneVt80)},
    {0x118F70, kRdIofxGpuSceneVt80, "IofxSceneGPU::vt80 render-prep", kProIofxGpuSceneVt80, sizeof(kProIofxGpuSceneVt80)},
    {0x11D930, kRdApexRenderVolumeUpdate, "ApexRenderVolume::vt10 update loop", kProApexRenderVolumeUpdate, sizeof(kProApexRenderVolumeUpdate)},
    {0x11D9E0, kRdApexRenderVolumeDispatch, "ApexRenderVolume::vt18 dispatch loop", kProApexRenderVolumeDispatch, sizeof(kProApexRenderVolumeDispatch)},
    {0xCBDF0, kRdBasicIosSceneCpuCtor, "BasicIosSceneCPU::ctor", kProBasicIosCpuCtor, sizeof(kProBasicIosCpuCtor)},
    {0xCC360, kRdBasicIosSceneGpuCtor, "BasicIosSceneGPU::ctor", kProBasicIosGpuCtor, sizeof(kProBasicIosGpuCtor)},
};

const RenderDiagTarget kTurbulenceRenderDiagTargets[] = {
    {0x994A0, kRdTurbSceneCpuCtor, "TurbulenceFSSceneCPU::ctor", kProTurbCpuCtor, sizeof(kProTurbCpuCtor)},
    {0x9BB60, kRdTurbSceneGpuCtor, "TurbulenceFSSceneGPU::ctor", kProTurbGpuCtor, sizeof(kProTurbGpuCtor)},
    {0x6C2A0, kRdTurbPrepareRenderResources, "TurbulenceFSActor::prepareRenderResources", kProTurbPrepare, sizeof(kProTurbPrepare)},
};

// APEX 1.3.1.5 targets: official NVIDIA PhysX System Software 9.23.1019 builds
// (installed under Engine\86C5F4F22ECD\). Same 16 functions as 1.3.1.3, located
// in task-12 (analysis/physx923_hook_rvas.md); all 16 8-byte prologues are
// byte-identical to 1.3.1.3. The three GPU-scene ctors changed logic/layout in
// 1.3.1.5, but their frame/argument shapes are unchanged, so the same detours
// (16-argument forwarding) apply. The 1.3.1.4 builds from 9.19 are NOT mapped
// and are intentionally rejected by the size check.
const RenderDiagTarget kParticlesRenderDiagTargets_1315[] = {
    {0x11A730, kRdIofxSceneCpu, "IofxSceneCPU::ctor", kProIofxSceneCpu, sizeof(kProIofxSceneCpu)},
    {0x11A790, kRdIofxSceneGpu, "IofxSceneGPU::ctor", kProIofxSceneGpu, sizeof(kProIofxSceneGpu)},
    {0x127E70, kRdIofxManagerCtor, "IofxManager::ctor", kProIofxManagerCtor, sizeof(kProIofxManagerCtor)},
    {0x147700, kRdIofxActorCpuCtor, "IofxActorCPU::ctor", kProIofxActorCpuCtor, sizeof(kProIofxActorCpuCtor)},
    {0x11EF20, kRdApexRenderVolumeCtor, "ApexRenderVolume::ctor", kProApexRenderVolumeCtor, sizeof(kProApexRenderVolumeCtor)},
    {0x11F1C0, kRdAddIofxActor, "ApexRenderVolume::addIofxActor", kProAddIofxActor, sizeof(kProAddIofxActor)},
    {0x125D80, kRdIofxManagerPrepare, "IofxManager::prepareRenderResources", kProIofxManagerPrepare, sizeof(kProIofxManagerPrepare)},
    {0x119B80, kRdIofxCpuSceneVt80, "IofxSceneCPU::vt80 render-prep", kProIofxCpuSceneVt80, sizeof(kProIofxCpuSceneVt80)},
    {0x119CE0, kRdIofxGpuSceneVt80, "IofxSceneGPU::vt80 render-prep", kProIofxGpuSceneVt80, sizeof(kProIofxGpuSceneVt80)},
    {0x11EC50, kRdApexRenderVolumeUpdate, "ApexRenderVolume::vt10 update loop", kProApexRenderVolumeUpdate, sizeof(kProApexRenderVolumeUpdate)},
    {0x11ED00, kRdApexRenderVolumeDispatch, "ApexRenderVolume::vt18 dispatch loop", kProApexRenderVolumeDispatch, sizeof(kProApexRenderVolumeDispatch)},
    {0xCC080, kRdBasicIosSceneCpuCtor, "BasicIosSceneCPU::ctor", kProBasicIosCpuCtor, sizeof(kProBasicIosCpuCtor)},
    {0xCC5F0, kRdBasicIosSceneGpuCtor, "BasicIosSceneGPU::ctor", kProBasicIosGpuCtor, sizeof(kProBasicIosGpuCtor)},
};

const RenderDiagTarget kTurbulenceRenderDiagTargets_1315[] = {
    {0x99810, kRdTurbSceneCpuCtor, "TurbulenceFSSceneCPU::ctor", kProTurbCpuCtor, sizeof(kProTurbCpuCtor)},
    {0x9BEF0, kRdTurbSceneGpuCtor, "TurbulenceFSSceneGPU::ctor", kProTurbGpuCtor, sizeof(kProTurbGpuCtor)},
    {0x6C5D0, kRdTurbPrepareRenderResources, "TurbulenceFSActor::prepareRenderResources", kProTurbPrepare, sizeof(kProTurbPrepare)},
};

const RenderDiagTarget kApexFrameworkRenderDiagTargets[] = {
    {0x1EED0, kRdApexSceneCtor, "ApexScene::ctor", kProApexSceneCtor, sizeof(kProApexSceneCtor)},
};

const RenderDiagTarget kGameRenderDiagTargets[] = {
    {0x6CBD90, kRdRenderSync, "ApexSceneRenderSyncCommand::sync", kProRenderSync, sizeof(kProRenderSync)},
    {0x6C90E0, kRdGameRenderableLoop, "ApexSceneRenderSyncCommand::renderable loop", kProGameRenderableLoop, sizeof(kProGameRenderableLoop)},
    {0x6D1E80, kRdGameVtfBind, "ApexSpriteVTF::bind", kProGameVtfBind, sizeof(kProGameVtfBind)},
    {0x6D2020, kRdGameVtfApply, "ApexSpriteVTF::apply", kProGameVtfApply, sizeof(kProGameVtfApply)},
};

bool GetModuleIdentity(HMODULE hMod, uint32_t& imageSize, uint64_t& fileSize) {
    if (hMod == nullptr) {
        return false;
    }
    const auto* base = reinterpret_cast<const uint8_t*>(hMod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    imageSize = nt->OptionalHeader.SizeOfImage;

    wchar_t path[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(hMod, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return false;
    }
    HANDLE hFile = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size{};
    const bool ok = GetFileSizeEx(hFile, &size) != 0;
    CloseHandle(hFile);
    if (!ok) {
        return false;
    }
    fileSize = static_cast<uint64_t>(size.QuadPart);
    return true;
}

void TryInstallRenderDiagHooks(HMODULE hMod,
                               const wchar_t* displayName,
                               uint32_t expectedImageSize,
                               uint64_t expectedFileSize,
                               const RenderDiagTarget* targets,
                               size_t targetCount) {
    if (!g_cfg.hookApexRenderDiag || hMod == nullptr) {
        return;
    }
    uint32_t imageSize = 0;
    uint64_t fileSize = 0;
    if (!GetModuleIdentity(hMod, imageSize, fileSize)) {
        LogLine("RENDERDIAG: cannot inspect %ls; render diag hooks skipped", displayName);
        return;
    }
    if (imageSize != expectedImageSize || fileSize != expectedFileSize) {
        LogLine("RENDERDIAG: %ls is NOT the expected build (SizeOfImage=0x%X expected 0x%X; file=%llu expected %llu); render diag hooks SKIPPED for this module",
                displayName,
                static_cast<unsigned>(imageSize),
                static_cast<unsigned>(expectedImageSize),
                static_cast<unsigned long long>(fileSize),
                static_cast<unsigned long long>(expectedFileSize));
        return;
    }

    const auto base = reinterpret_cast<uintptr_t>(hMod);
    size_t installed = 0;
    for (size_t i = 0; i < targetCount; ++i) {
        const RenderDiagTarget& t = targets[i];
        if (g_renderDiagOrig[t.id] != nullptr) {
            ++installed;
            continue;
        }
        void* target = reinterpret_cast<void*>(base + t.rva);
        if (std::memcmp(target, t.prologue, t.prologueLen) != 0) {
            LogLine("RENDERDIAG: %s prologue MISMATCH at %p (+0x%X); hook skipped",
                    t.label, target, static_cast<unsigned>(t.rva));
            continue;
        }
        RenderDiagFn detour = GetRenderDiagDetour(t.id);
        if (detour == nullptr) {
            continue;
        }
        const MH_STATUS s1 = MH_CreateHook(target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(&g_renderDiagOrig[t.id]));
        const MH_STATUS s2 = (s1 == MH_OK) ? MH_EnableHook(target) : s1;
        if (s1 == MH_OK && s2 == MH_OK) {
            ++installed;
            LogLine("RENDERDIAG: hooked %s at %p (+0x%X)", t.label, target, static_cast<unsigned>(t.rva));
        } else {
            LogLine("RENDERDIAG: FAILED to hook %s at %p (+0x%X) MH status create=%d enable=%d",
                    t.label, target, static_cast<unsigned>(t.rva), static_cast<int>(s1), static_cast<int>(s2));
            g_renderDiagOrig[t.id] = nullptr;
        }
    }
    LogLine("RENDERDIAG: %ls base=%p SizeOfImage=0x%X file=%llu: %u/%u hooks installed",
            displayName,
            hMod,
            static_cast<unsigned>(imageSize),
            static_cast<unsigned long long>(fileSize),
            static_cast<unsigned>(installed),
            static_cast<unsigned>(targetCount));
}

std::atomic<bool> g_renderDiagParticlesAttempted{false};
std::atomic<bool> g_renderDiagTurbulenceAttempted{false};
std::atomic<bool> g_renderDiagApexFrameworkAttempted{false};
std::atomic<bool> g_renderDiagGameAttempted{false};

void InstallRenderDiagForParticles(HMODULE hMod) {
    if (!g_cfg.hookApexRenderDiag || hMod == nullptr || g_renderDiagParticlesAttempted.exchange(true)) {
        return;
    }
    uint32_t imageSize = 0;
    uint64_t fileSize = 0;
    if (!GetModuleIdentity(hMod, imageSize, fileSize)) {
        LogLine("RENDERDIAG: cannot inspect %ls; render diag hooks skipped", L"APEX_Particles_x64.dll");
        return;
    }
    if (imageSize == 0x895000u && fileSize == 8347536ULL) {
        TryInstallRenderDiagHooks(hMod, L"APEX_Particles_x64.dll 1.3.1.3", 0x895000u, 8347536ULL,
                                  kParticlesRenderDiagTargets, sizeof(kParticlesRenderDiagTargets) / sizeof(kParticlesRenderDiagTargets[0]));
    } else if (imageSize == 0xB35000u && fileSize == 11107368ULL) {
        TryInstallRenderDiagHooks(hMod, L"APEX_Particles_x64.dll 1.3.1.5 (PhysX 9.23)", 0xB35000u, 11107368ULL,
                                  kParticlesRenderDiagTargets_1315, sizeof(kParticlesRenderDiagTargets_1315) / sizeof(kParticlesRenderDiagTargets_1315[0]));
    } else {
        LogLine("RENDERDIAG: APEX_Particles_x64.dll is NOT a supported build (SizeOfImage=0x%X, file=%llu; supported: 1.3.1.3 0x895000/8347536, 1.3.1.5 0xB35000/11107368); render diag hooks SKIPPED for this module",
                static_cast<unsigned>(imageSize), static_cast<unsigned long long>(fileSize));
    }
}

void InstallRenderDiagForTurbulence(HMODULE hMod) {
    if (!g_cfg.hookApexRenderDiag || hMod == nullptr || g_renderDiagTurbulenceAttempted.exchange(true)) {
        return;
    }
    uint32_t imageSize = 0;
    uint64_t fileSize = 0;
    if (!GetModuleIdentity(hMod, imageSize, fileSize)) {
        LogLine("RENDERDIAG: cannot inspect %ls; render diag hooks skipped", L"APEX_TurbulenceFS_x64.dll");
        return;
    }
    if (imageSize == 0x444000u && fileSize == 4233104ULL) {
        TryInstallRenderDiagHooks(hMod, L"APEX_TurbulenceFS_x64.dll 1.3.1.3", 0x444000u, 4233104ULL,
                                  kTurbulenceRenderDiagTargets, sizeof(kTurbulenceRenderDiagTargets) / sizeof(kTurbulenceRenderDiagTargets[0]));
    } else if (imageSize == 0x4C8000u && fileSize == 4775464ULL) {
        TryInstallRenderDiagHooks(hMod, L"APEX_TurbulenceFS_x64.dll 1.3.1.5 (PhysX 9.23)", 0x4C8000u, 4775464ULL,
                                  kTurbulenceRenderDiagTargets_1315, sizeof(kTurbulenceRenderDiagTargets_1315) / sizeof(kTurbulenceRenderDiagTargets_1315[0]));
    } else {
        LogLine("RENDERDIAG: APEX_TurbulenceFS_x64.dll is NOT a supported build (SizeOfImage=0x%X, file=%llu; supported: 1.3.1.3 0x444000/4233104, 1.3.1.5 0x4C8000/4775464); render diag hooks SKIPPED for this module",
                static_cast<unsigned>(imageSize), static_cast<unsigned long long>(fileSize));
    }
}

void InstallRenderDiagForApexFramework(HMODULE hMod) {
    if (!g_cfg.hookApexRenderDiag || hMod == nullptr || g_renderDiagApexFrameworkAttempted.exchange(true)) {
        return;
    }
    TryInstallRenderDiagHooks(hMod, L"ApexFramework_x64.dll", 0x12E000u, 1205136ULL,
                              kApexFrameworkRenderDiagTargets, sizeof(kApexFrameworkRenderDiagTargets) / sizeof(kApexFrameworkRenderDiagTargets[0]));
}

void InstallRenderDiagForGame(HMODULE hExe) {
    if (!g_cfg.hookApexRenderDiag || hExe == nullptr || g_renderDiagGameAttempted.exchange(true)) {
        return;
    }
    TryInstallRenderDiagHooks(hExe, L"BatmanAK.exe", 0x4398000u, 54632960ULL,
                              kGameRenderDiagTargets, sizeof(kGameRenderDiagTargets) / sizeof(kGameRenderDiagTargets[0]));
}

void TryInstallRenderDiagLoadedModules() {
    if (!g_cfg.hookApexRenderDiag) {
        return;
    }
    InstallRenderDiagForGame(GetModuleHandleW(nullptr));
    if (HMODULE h = GetModuleHandleW(L"APEX_Particles_x64.dll")) {
        InstallRenderDiagForParticles(h);
    }
    if (HMODULE h = GetModuleHandleW(L"APEX_TurbulenceFS_x64.dll")) {
        InstallRenderDiagForTurbulence(h);
    }
    if (HMODULE h = GetModuleHandleW(L"ApexFramework_x64.dll")) {
        InstallRenderDiagForApexFramework(h);
    }
}

// ---------------------------------------------------------------------------
// Optional APEX/PhysX task profiler (ProfileApexTasks=1, default off)
// Tasks are executed through ExecutePxTask() on the WorkStealingCpuDispatcher
// (or inline on the submitting thread when no worker is available). For each
// executed task we record the virtual getName() result and wall-clock run()
// time, aggregate per task name, log a 1-second window (top consumers, task
// sum, process CPU cores used) and a cumulative top list every 15 seconds.
// This shows whether CPU APEX smoke tasks actually execute during a benchmark.
// ---------------------------------------------------------------------------
constexpr uint32_t kProfileMaxNames = 128;
constexpr uint64_t kProfileSlowThresholdUs = 2000; // log first 300 tasks >= 2 ms
constexpr uint32_t kProfileSlowLogBudget = 300;
constexpr uint32_t kProfileWindowTop = 8;
constexpr uint32_t kProfileCumulativeTop = 12;
constexpr uint64_t kProfileCumulativeIntervalSeconds = 15;

struct TaskProfileEntry {
    char name[96];
    uint64_t count;
    uint64_t totalUs;
    uint64_t maxUs;
};

struct TaskProfilerState {
    SRWLOCK lock;
    TaskProfileEntry window[kProfileMaxNames];
    uint32_t windowCount;
    uint32_t windowOverflowCount;
    uint64_t windowOverflowUs;
    uint64_t windowTaskCount;
    uint64_t windowTaskUs;
    TaskProfileEntry cumulative[kProfileMaxNames];
    uint32_t cumulativeCount;
    uint32_t cumulativeOverflowCount;
    uint64_t cumulativeOverflowUs;
    uint64_t cumulativeTaskCount;
    uint64_t cumulativeTaskUs;
    uint64_t qpcFreq;
    uint64_t startTick;
    uint64_t windowStartTick;
    uint64_t lastFlushTick;
    uint64_t lastCumulativeLogTick;
    uint64_t startProcKernel;
    uint64_t startProcUser;
    uint64_t lastProcKernel;
    uint64_t lastProcUser;
};

TaskProfilerState g_prof{};
std::atomic<uint32_t> g_slowTasksLogged{0};

uint64_t ReadQpc() {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return static_cast<uint64_t>(value.QuadPart);
}

bool ReadProcessCpuTime(uint64_t& kernel, uint64_t& user) {
    FILETIME creation{}, exitTime{}, kernelTime{}, userTime{};
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernelTime, &userTime)) {
        return false;
    }
    kernel = (static_cast<uint64_t>(kernelTime.dwHighDateTime) << 32) | kernelTime.dwLowDateTime;
    user = (static_cast<uint64_t>(userTime.dwHighDateTime) << 32) | userTime.dwLowDateTime;
    return true;
}

double TicksToMs(uint64_t ticks, uint64_t freq) {
    return freq != 0 ? static_cast<double>(ticks) * 1000.0 / static_cast<double>(freq) : 0.0;
}

TaskProfileEntry* FindOrAddTaskEntry(TaskProfileEntry* entries, uint32_t& count, const char* name) {
    for (uint32_t i = 0; i < count; ++i) {
        if (std::strcmp(entries[i].name, name) == 0) {
            return &entries[i];
        }
    }
    if (count >= kProfileMaxNames) {
        return nullptr;
    }
    TaskProfileEntry& entry = entries[count++];
    std::memset(&entry, 0, sizeof(entry));
    size_t i = 0;
    for (; i + 1 < sizeof(entry.name) && name[i] != '\0'; ++i) {
        entry.name[i] = name[i];
    }
    entry.name[i] = '\0';
    return &entry;
}

void SortTaskEntries(TaskProfileEntry* entries, uint32_t count) {
    std::sort(entries, entries + count, [](const TaskProfileEntry& a, const TaskProfileEntry& b) {
        if (a.totalUs != b.totalUs) {
            return a.totalUs > b.totalUs;
        }
        return a.count > b.count;
    });
}

void InitTaskProfiler(uint32_t workerCount) {
    if (!g_cfg.profileApexTasks) {
        return;
    }
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    g_prof.qpcFreq = freq.QuadPart > 0 ? static_cast<uint64_t>(freq.QuadPart) : 1;
    const uint64_t now = ReadQpc();
    g_prof.startTick = now;
    g_prof.windowStartTick = now;
    g_prof.lastFlushTick = now;
    g_prof.lastCumulativeLogTick = now;
    uint64_t kernel = 0;
    uint64_t user = 0;
    if (ReadProcessCpuTime(kernel, user)) {
        g_prof.startProcKernel = kernel;
        g_prof.startProcUser = user;
        g_prof.lastProcKernel = kernel;
        g_prof.lastProcUser = user;
    }
    LogLine("PROF: enabled window=1.0s cumulativeEvery=%llus slowThreshold=%lluus slowLogBudget=%u maxNames=%u workers=%u qpcFreq=%llu",
            static_cast<unsigned long long>(kProfileCumulativeIntervalSeconds),
            static_cast<unsigned long long>(kProfileSlowThresholdUs),
            kProfileSlowLogBudget,
            kProfileMaxNames,
            workerCount,
            static_cast<unsigned long long>(g_prof.qpcFreq));
}

void FlushProfileWindow(TaskProfileEntry* entries,
                        uint32_t count,
                        uint32_t overflowCount,
                        uint64_t overflowUs,
                        uint64_t taskCount,
                        uint64_t taskUs,
                        uint64_t wallStartTick,
                        uint64_t wallEndTick,
                        uint64_t prevKernel,
                        uint64_t prevUser,
                        uint64_t curKernel,
                        uint64_t curUser) {
    SortTaskEntries(entries, count);
    const double wallMs = TicksToMs(wallEndTick - wallStartTick, g_prof.qpcFreq);
    const double procCpuMs = static_cast<double>((curKernel - prevKernel) + (curUser - prevUser)) / 10000.0;
    const double sumTaskMs = static_cast<double>(taskUs) / 1000.0;
    const double avgCores = wallMs > 0.0 ? procCpuMs / wallMs : 0.0;
    const double taskParallelism = wallMs > 0.0 ? sumTaskMs / wallMs : 0.0;
    LogLine("PROF window %.2fs: tasks=%llu sumTaskMs=%.1f procCpuMs=%.1f avgCores=%.2f taskParallelism=%.2f distinct=%u overflowTasks=%u overflowMs=%.1f",
            wallMs / 1000.0,
            static_cast<unsigned long long>(taskCount),
            sumTaskMs,
            procCpuMs,
            avgCores,
            taskParallelism,
            count,
            overflowCount,
            static_cast<double>(overflowUs) / 1000.0);
    const uint32_t top = std::min(count, kProfileWindowTop);
    for (uint32_t i = 0; i < top; ++i) {
        const TaskProfileEntry& e = entries[i];
        LogLine("PROF   task[%u] \"%s\" count=%llu totalMs=%.1f avgMs=%.3f maxMs=%.2f",
                i + 1,
                e.name,
                static_cast<unsigned long long>(e.count),
                static_cast<double>(e.totalUs) / 1000.0,
                e.count != 0 ? static_cast<double>(e.totalUs) / static_cast<double>(e.count) / 1000.0 : 0.0,
                static_cast<double>(e.maxUs) / 1000.0);
    }
    if (overflowCount != 0) {
        LogLine("PROF   overflow \"<further task names>\" count=%u totalMs=%.1f",
                overflowCount,
                static_cast<double>(overflowUs) / 1000.0);
    }
}

void LogCumulativeProfile() {
    if (!g_cfg.profileApexTasks || g_prof.qpcFreq == 0) {
        return;
    }
    TaskProfileEntry* copy = static_cast<TaskProfileEntry*>(
        HeapAlloc(GetProcessHeap(), 0, sizeof(TaskProfileEntry) * kProfileMaxNames));
    uint32_t count = 0;
    uint32_t overflowCount = 0;
    uint64_t overflowUs = 0;
    uint64_t taskCount = 0;
    uint64_t taskUs = 0;
    uint64_t startTick = 0;
    uint64_t nowTick = 0;
    uint64_t startK = 0;
    uint64_t startU = 0;
    uint64_t curK = 0;
    uint64_t curU = 0;
    AcquireSRWLockExclusive(&g_prof.lock);
    if (copy != nullptr) {
        count = g_prof.cumulativeCount;
        std::memcpy(copy, g_prof.cumulative, sizeof(TaskProfileEntry) * count);
    }
    overflowCount = g_prof.cumulativeOverflowCount;
    overflowUs = g_prof.cumulativeOverflowUs;
    taskCount = g_prof.cumulativeTaskCount;
    taskUs = g_prof.cumulativeTaskUs;
    startTick = g_prof.startTick;
    startK = g_prof.startProcKernel;
    startU = g_prof.startProcUser;
    nowTick = ReadQpc();
    if (!ReadProcessCpuTime(curK, curU)) {
        curK = startK;
        curU = startU;
    }
    ReleaseSRWLockExclusive(&g_prof.lock);

    if (copy == nullptr) {
        if (g_cfg.hookApexRenderDiag) {
            LogRenderDiagSummary();
        }
        return;
    }
    SortTaskEntries(copy, count);
    const double wallMs = TicksToMs(nowTick - startTick, g_prof.qpcFreq);
    const double procCpuMs = static_cast<double>((curK - startK) + (curU - startU)) / 10000.0;
    const double sumTaskMs = static_cast<double>(taskUs) / 1000.0;
    const double avgCores = wallMs > 0.0 ? procCpuMs / wallMs : 0.0;
    const double taskParallelism = wallMs > 0.0 ? sumTaskMs / wallMs : 0.0;
    LogLine("PROF CUM t=%.1fs: tasks=%llu sumTaskMs=%.1f procCpuMs=%.1f avgCores=%.2f taskParallelism=%.2f distinct=%u overflowTasks=%u",
            wallMs / 1000.0,
            static_cast<unsigned long long>(taskCount),
            sumTaskMs,
            procCpuMs,
            avgCores,
            taskParallelism,
            count,
            overflowCount);
    const uint32_t top = std::min(count, kProfileCumulativeTop);
    for (uint32_t i = 0; i < top; ++i) {
        const TaskProfileEntry& e = copy[i];
        LogLine("PROF CUM   task[%u] \"%s\" count=%llu totalMs=%.1f avgMs=%.3f maxMs=%.2f",
                i + 1,
                e.name,
                static_cast<unsigned long long>(e.count),
                static_cast<double>(e.totalUs) / 1000.0,
                e.count != 0 ? static_cast<double>(e.totalUs) / static_cast<double>(e.count) / 1000.0 : 0.0,
                static_cast<double>(e.maxUs) / 1000.0);
    }
    if (overflowCount != 0) {
        LogLine("PROF CUM   overflow \"<further task names>\" count=%u totalMs=%.1f",
                overflowCount,
                static_cast<double>(overflowUs) / 1000.0);
    }
    if (g_cfg.hookApexRenderDiag) {
        LogRenderDiagSummary();
    }
    HeapFree(GetProcessHeap(), 0, copy);
}

void ProfileRecordTask(const char* name, uint64_t elapsedUs, int32_t workerIdx) {
    if (g_prof.qpcFreq == 0) {
        return;
    }
    const uint64_t now = ReadQpc();
    const uint64_t flushInterval = g_prof.qpcFreq;
    const uint64_t cumInterval = g_prof.qpcFreq * kProfileCumulativeIntervalSeconds;
    const bool mightFlush = (now - g_prof.lastFlushTick >= flushInterval) ||
                            (now - g_prof.lastCumulativeLogTick >= cumInterval);

    TaskProfileEntry* windowCopy = nullptr;
    if (mightFlush) {
        windowCopy = static_cast<TaskProfileEntry*>(
            HeapAlloc(GetProcessHeap(), 0, sizeof(TaskProfileEntry) * kProfileMaxNames));
    }
    uint32_t windowCopyCount = 0;
    uint32_t windowCopyOverflowCount = 0;
    uint64_t windowCopyOverflowUs = 0;
    uint64_t windowTaskCount = 0;
    uint64_t windowTaskUs = 0;
    uint64_t flushStartTick = 0;
    uint64_t flushEndTick = 0;
    uint64_t prevKernel = 0;
    uint64_t prevUser = 0;
    uint64_t curKernel = 0;
    uint64_t curUser = 0;
    bool doFlush = false;
    bool doCumulative = false;

    AcquireSRWLockExclusive(&g_prof.lock);
    TaskProfileEntry* windowEntry = FindOrAddTaskEntry(g_prof.window, g_prof.windowCount, name);
    if (windowEntry != nullptr) {
        windowEntry->count += 1;
        windowEntry->totalUs += elapsedUs;
        if (elapsedUs > windowEntry->maxUs) {
            windowEntry->maxUs = elapsedUs;
        }
    } else {
        g_prof.windowOverflowCount += 1;
        g_prof.windowOverflowUs += elapsedUs;
    }
    g_prof.windowTaskCount += 1;
    g_prof.windowTaskUs += elapsedUs;

    TaskProfileEntry* cumulativeEntry = FindOrAddTaskEntry(g_prof.cumulative, g_prof.cumulativeCount, name);
    if (cumulativeEntry != nullptr) {
        cumulativeEntry->count += 1;
        cumulativeEntry->totalUs += elapsedUs;
        if (elapsedUs > cumulativeEntry->maxUs) {
            cumulativeEntry->maxUs = elapsedUs;
        }
    } else {
        g_prof.cumulativeOverflowCount += 1;
        g_prof.cumulativeOverflowUs += elapsedUs;
    }
    g_prof.cumulativeTaskCount += 1;
    g_prof.cumulativeTaskUs += elapsedUs;

    if (windowCopy != nullptr && now - g_prof.lastFlushTick >= flushInterval) {
        doFlush = true;
        windowCopyCount = g_prof.windowCount;
        std::memcpy(windowCopy, g_prof.window, sizeof(TaskProfileEntry) * windowCopyCount);
        windowCopyOverflowCount = g_prof.windowOverflowCount;
        windowCopyOverflowUs = g_prof.windowOverflowUs;
        windowTaskCount = g_prof.windowTaskCount;
        windowTaskUs = g_prof.windowTaskUs;
        flushStartTick = g_prof.windowStartTick;
        flushEndTick = now;
        g_prof.windowStartTick = now;
        g_prof.lastFlushTick = now;
        std::memset(g_prof.window, 0, sizeof(g_prof.window));
        g_prof.windowCount = 0;
        g_prof.windowOverflowCount = 0;
        g_prof.windowOverflowUs = 0;
        g_prof.windowTaskCount = 0;
        g_prof.windowTaskUs = 0;
        prevKernel = g_prof.lastProcKernel;
        prevUser = g_prof.lastProcUser;
        if (ReadProcessCpuTime(curKernel, curUser)) {
            g_prof.lastProcKernel = curKernel;
            g_prof.lastProcUser = curUser;
        } else {
            curKernel = prevKernel;
            curUser = prevUser;
        }
    }
    if (now - g_prof.lastCumulativeLogTick >= cumInterval) {
        doCumulative = true;
        g_prof.lastCumulativeLogTick = now;
    }
    ReleaseSRWLockExclusive(&g_prof.lock);

    bool logSlow = false;
    uint32_t slowIndex = 0;
    if (elapsedUs >= kProfileSlowThresholdUs) {
        uint32_t current = g_slowTasksLogged.load(std::memory_order_relaxed);
        while (current < kProfileSlowLogBudget) {
            if (g_slowTasksLogged.compare_exchange_weak(current, current + 1, std::memory_order_relaxed)) {
                logSlow = true;
                slowIndex = current + 1;
                break;
            }
        }
    }

    if (doFlush && windowCopy != nullptr) {
        FlushProfileWindow(windowCopy, windowCopyCount, windowCopyOverflowCount, windowCopyOverflowUs,
                           windowTaskCount, windowTaskUs, flushStartTick, flushEndTick,
                           prevKernel, prevUser, curKernel, curUser);
    }
    if (windowCopy != nullptr) {
        HeapFree(GetProcessHeap(), 0, windowCopy);
    }
    if (doCumulative) {
        LogCumulativeProfile();
    }
    if (logSlow) {
        LogLine("PROF SLOW #%u: %.2f ms task=\"%s\" worker=%d",
                slowIndex,
                static_cast<double>(elapsedUs) / 1000.0,
                name,
                workerIdx);
    }
}

// ---------------------------------------------------------------------------
// Exact Verified x64 PhysX 3.3.1 Vtables: PxBaseTask & WorkStealingCpuDispatcher
// ---------------------------------------------------------------------------
class ExactPxBaseTask {
public:
    virtual ~ExactPxBaseTask() = default;              // Slot 0 (+0x00)
    virtual void run() = 0;                            // Slot 1 (+0x08)
    virtual const char* getName() const = 0;           // Slot 2 (+0x10)
    virtual void addReference() = 0;                   // Slot 3 (+0x18)
    virtual void removeReference() = 0;                // Slot 4 (+0x20)
    virtual int32_t getReference() const = 0;          // Slot 5 (+0x28)
    virtual void release() = 0;                        // Slot 6 (+0x30)
};

thread_local int32_t t_workerIndex = -1;

__declspec(noinline) void ExecutePxTask(ExactPxBaseTask* task) {
    if (!g_cfg.profileApexTasks || g_prof.qpcFreq == 0) {
        task->run();     // call qword ptr [vtable + 0x08]
        task->release(); // call qword ptr [vtable + 0x30]
        return;
    }

    char taskName[96];
    const char* rawName = nullptr;
    if (task != nullptr) {
        rawName = task->getName(); // Slot 2 (+0x10)
    }
    if (rawName != nullptr) {
        size_t i = 0;
        for (; i + 1 < sizeof(taskName) && rawName[i] != '\0'; ++i) {
            taskName[i] = rawName[i];
        }
        taskName[i] = '\0';
    } else {
        std::snprintf(taskName, sizeof(taskName), "<null-name>");
    }

    LARGE_INTEGER t0{};
    LARGE_INTEGER t1{};
    QueryPerformanceCounter(&t0);
    task->run();
    QueryPerformanceCounter(&t1);
    const uint64_t elapsedUs = (t1.QuadPart > t0.QuadPart)
        ? (static_cast<uint64_t>(t1.QuadPart - t0.QuadPart) * 1000000ULL / g_prof.qpcFreq)
        : 0ULL;
    const int32_t workerIdx = t_workerIndex;
    task->release();
    ProfileRecordTask(taskName, elapsedUs, workerIdx);
}

class WorkStealingCpuDispatcher {
public:
    // Slot 0 (+0x00)
    virtual void submitTask(ExactPxBaseTask& task) {
        ensureStarted();

        const uint32_t n = m_workerCount;
        if (n == 0 || m_queues.empty()) {
            ExecutePxTask(&task);
            return;
        }

        uint32_t targetIdx;
        if (t_workerIndex >= 0 && static_cast<uint32_t>(t_workerIndex) < n) {
            targetIdx = static_cast<uint32_t>(t_workerIndex);
        } else {
            targetIdx = m_rrCounter.fetch_add(1u, std::memory_order_relaxed) % n;
        }

        WorkerQueue& q = *m_queues[targetIdx];
        AcquireSRWLockExclusive(&q.lock);
        m_pendingTasks.fetch_add(1, std::memory_order_acq_rel);
        q.tasks.push_back(&task);
        ReleaseSRWLockExclusive(&q.lock);

        AcquireSRWLockExclusive(&m_wakeLock);
        WakeConditionVariable(&m_wakeCv);
        ReleaseSRWLockExclusive(&m_wakeLock);
    }

    // Slot 1 (+0x08)
    virtual uint32_t getWorkerCount() const {
        return m_workerCount;
    }

    // Slot 2 (+0x10)
    virtual ~WorkStealingCpuDispatcher() {
        shutdown(false);
    }

    // Slot 3 (+0x18) - matches PxDefaultCpuDispatcher::release() (safe no-op for static singleton)
    virtual void release() {
    }

    void configure(uint32_t workers) {
        m_workerCount = workers;
    }

    void ensureStarted() {
        InitOnceExecuteOnce(&m_initOnce, &InitOnceCallback, this, nullptr);
    }

    void shutdown(bool processTerminating) {
        if (!m_started.load(std::memory_order_acquire)) {
            return;
        }
        m_stop.store(true, std::memory_order_release);
        AcquireSRWLockExclusive(&m_wakeLock);
        WakeAllConditionVariable(&m_wakeCv);
        ReleaseSRWLockExclusive(&m_wakeLock);

        if (!processTerminating && !m_threads.empty()) {
            for (HANDLE h : m_threads) {
                if (h != nullptr) {
                    WaitForSingleObject(h, 2000);
                    CloseHandle(h);
                }
            }
            m_threads.clear();
        }
        for (WorkerQueue* q : m_queues) {
            delete q;
        }
        m_queues.clear();
        m_started.store(false, std::memory_order_release);
    }

private:
    struct WorkerQueue {
        SRWLOCK lock = SRWLOCK_INIT;
        std::deque<ExactPxBaseTask*> tasks;
    };

    struct WorkerArg {
        WorkStealingCpuDispatcher* self;
        uint32_t index;
    };

    static BOOL CALLBACK InitOnceCallback(PINIT_ONCE, PVOID param, PVOID*) {
        static_cast<WorkStealingCpuDispatcher*>(param)->startWorkers();
        return TRUE;
    }

    static DWORD WINAPI WorkerThreadProc(LPVOID param) {
        auto* arg = static_cast<WorkerArg*>(param);
        WorkStealingCpuDispatcher* self = arg->self;
        const uint32_t idx = arg->index;
        delete arg;
        self->workerLoop(idx);
        return 0;
    }

    void startWorkers() {
        const uint32_t n = m_workerCount;
        m_queues.reserve(n);
        m_threads.reserve(n);
        for (uint32_t i = 0; i < n; ++i) {
            m_queues.push_back(new WorkerQueue());
        }
        for (uint32_t i = 0; i < n; ++i) {
            auto* arg = new WorkerArg{this, i};
            HANDLE h = CreateThread(nullptr, 0, &WorkerThreadProc, arg, 0, nullptr);
            if (h != nullptr) {
                m_threads.push_back(h);
            } else {
                delete arg;
            }
        }
        m_started.store(true, std::memory_order_release);
        LogLine("WorkStealingCpuDispatcher started %u worker thread(s) (actual handles=%zu).",
                n, m_threads.size());
    }

    ExactPxBaseTask* tryPopLocal(uint32_t idx) {
        WorkerQueue& q = *m_queues[idx];
        ExactPxBaseTask* task = nullptr;
        AcquireSRWLockExclusive(&q.lock);
        if (!q.tasks.empty()) {
            task = q.tasks.back(); // LIFO local pop for cache locality
            q.tasks.pop_back();
        }
        ReleaseSRWLockExclusive(&q.lock);
        return task;
    }

    ExactPxBaseTask* trySteal(uint32_t selfIdx) {
        const uint32_t n = static_cast<uint32_t>(m_queues.size());
        for (uint32_t offset = 1; offset < n; ++offset) {
            const uint32_t victim = (selfIdx + offset) % n;
            WorkerQueue& q = *m_queues[victim];
            ExactPxBaseTask* task = nullptr;
            AcquireSRWLockExclusive(&q.lock);
            if (!q.tasks.empty()) {
                task = q.tasks.front(); // FIFO steal from victim
                q.tasks.pop_front();
            }
            ReleaseSRWLockExclusive(&q.lock);
            if (task != nullptr) {
                return task;
            }
        }
        return nullptr;
    }

    void workerLoop(uint32_t idx) {
        t_workerIndex = static_cast<int32_t>(idx);
        while (!m_stop.load(std::memory_order_acquire)) {
            ExactPxBaseTask* task = tryPopLocal(idx);
            if (task == nullptr) {
                task = trySteal(idx);
            }
            if (task != nullptr) {
                m_pendingTasks.fetch_sub(1, std::memory_order_acq_rel);
                ExecutePxTask(task);
                continue;
            }

            if (m_pendingTasks.load(std::memory_order_acquire) > 0) {
                for (int spin = 0; spin < 64 && !m_stop.load(std::memory_order_acquire); ++spin) {
                    if (m_pendingTasks.load(std::memory_order_acquire) == 0) {
                        break;
                    }
                    YieldProcessor();
                    task = tryPopLocal(idx);
                    if (task == nullptr) {
                        task = trySteal(idx);
                    }
                    if (task != nullptr) {
                        break;
                    }
                }
                if (task != nullptr) {
                    m_pendingTasks.fetch_sub(1, std::memory_order_acq_rel);
                    ExecutePxTask(task);
                    continue;
                }
            }

            AcquireSRWLockExclusive(&m_wakeLock);
            if (!m_stop.load(std::memory_order_acquire) &&
                m_pendingTasks.load(std::memory_order_acquire) == 0) {
                SleepConditionVariableSRW(&m_wakeCv, &m_wakeLock, 15, 0);
            }
            ReleaseSRWLockExclusive(&m_wakeLock);
        }
    }

    uint32_t m_workerCount = 8;
    INIT_ONCE m_initOnce = INIT_ONCE_STATIC_INIT;
    std::atomic<bool> m_started{false};
    std::atomic<bool> m_stop{false};
    std::atomic<uint32_t> m_rrCounter{0};
    std::atomic<int64_t> m_pendingTasks{0};
    SRWLOCK m_wakeLock = SRWLOCK_INIT;
    CONDITION_VARIABLE m_wakeCv = CONDITION_VARIABLE_INIT;
    std::vector<WorkerQueue*> m_queues;
    std::vector<HANDLE> m_threads;
};

WorkStealingCpuDispatcher g_cpuDispatcher;

// ---------------------------------------------------------------------------
// Hook State & Function Typedefs
// ---------------------------------------------------------------------------
using PxCreateBasePhysics_t = void* (__fastcall*)(uint32_t version, void* foundation, const void* tolerancesScale, bool trackOutstandingAllocations, void* profileZoneManager);
using PxGetPhysics_t = void* (__fastcall*)();
using PxPhysics_createScene_t = void* (__fastcall*)(void* self, const uint8_t* sceneDesc);

using NxCreateApexSDK_t = void* (__fastcall*)(const void* desc, void* errorCode, uint32_t sdkVersion);
using NxGetApexSDK_t = void* (__fastcall*)();
using NxApexSDK_createScene_t = void* (__fastcall*)(void* self, const uint8_t* apexSceneDesc);

using UsingDedicatedPhysXGpuDLL_t = int (__fastcall*)();
using CuDeviceComputeCapability_t = int (__fastcall*)(int* major, int* minor, int dev);
using CuDeviceGetAttribute_t = int (__fastcall*)(int* pi, int attrib, int dev);

PxCreateBasePhysics_t g_origPxCreateBasePhysics = nullptr;
PxPhysics_createScene_t g_origPxPhysicsCreateScene = nullptr;
NxCreateApexSDK_t g_origNxCreateApexSDK = nullptr;
NxApexSDK_createScene_t g_origNxApexSDKCreateScene = nullptr;

UsingDedicatedPhysXGpuDLL_t g_origUsingDedicatedPhysXGpuDLL = nullptr;
CuDeviceComputeCapability_t g_origCuDeviceComputeCapability = nullptr;
CuDeviceGetAttribute_t g_origCuDeviceGetAttribute = nullptr;

std::atomic<bool> g_pxCreateBaseHooked{false};
std::atomic<bool> g_pxCreateSceneHooked{false};
std::atomic<bool> g_apexCreateSdkHooked{false};
std::atomic<bool> g_apexCreateSceneHooked{false};
std::atomic<bool> g_nvcudaHooked{false};
std::atomic<bool> g_physxGpuHooked{false};
std::atomic<uint32_t> g_pxSceneCreateCount{0};
std::atomic<uint32_t> g_apexSceneCreateCount{0};
std::atomic<bool> g_lateModuleListLogged{false};

// ---------------------------------------------------------------------------
// Hook Implementations
// ---------------------------------------------------------------------------
void* __fastcall Hook_PxPhysics_createScene(void* self, const uint8_t* sceneDesc) {
    g_cpuDispatcher.ensureStarted();
    const uint32_t sceneIndex = g_pxSceneCreateCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!g_lateModuleListLogged.exchange(true, std::memory_order_relaxed)) {
        LogLoadedModules("first-PxScene");
    }

    if (sceneDesc == nullptr) {
        return g_origPxPhysicsCreateScene(self, sceneDesc);
    }

    alignas(16) uint8_t patchedDesc[0x100]{};
    std::memcpy(patchedDesc, sceneDesc, kPxSceneDescCopySize);

    void* origCpu = *reinterpret_cast<void* const*>(patchedDesc + kPxSceneDescCpuDispatcherOffset);
    void* origGpu = *reinterpret_cast<void* const*>(patchedDesc + kPxSceneDescGpuDispatcherOffset);

    *reinterpret_cast<void**>(patchedDesc + kPxSceneDescCpuDispatcherOffset) = static_cast<void*>(&g_cpuDispatcher);
    if (g_cfg.routeZeroPtxApexToCpu && !g_cfg.allowPhysX3GpuDispatcher) {
        *reinterpret_cast<void**>(patchedDesc + kPxSceneDescGpuDispatcherOffset) = nullptr;
    }

    void* newCpu = *reinterpret_cast<void* const*>(patchedDesc + kPxSceneDescCpuDispatcherOffset);
    void* newGpu = *reinterpret_cast<void* const*>(patchedDesc + kPxSceneDescGpuDispatcherOffset);
    LogLine("PxPhysics::createScene #%u(self=%p): cpuDispatcher %p -> %p (workers=%u), gpuDispatcher %p -> %p",
            sceneIndex, self, origCpu, newCpu, g_cpuDispatcher.getWorkerCount(), origGpu, newGpu);

    return g_origPxPhysicsCreateScene(self, patchedDesc);
}

void InstallPxPhysicsVtableHook(void* pxPhysics) {
    if (pxPhysics == nullptr) {
        return;
    }
    bool expected = false;
    if (!g_pxCreateSceneHooked.compare_exchange_strong(expected, true)) {
        return;
    }
    void** vtable = *reinterpret_cast<void***>(pxPhysics);
    void* target = vtable[kPxPhysicsCreateSceneSlot];
    const MH_STATUS s1 = MH_CreateHook(target, reinterpret_cast<void*>(&Hook_PxPhysics_createScene), reinterpret_cast<void**>(&g_origPxPhysicsCreateScene));
    const MH_STATUS s2 = (s1 == MH_OK) ? MH_EnableHook(target) : s1;
    LogLine("Hooked PxPhysics::createScene slot %u (+0xB0) at %p (MH status=%d).",
            kPxPhysicsCreateSceneSlot, target, static_cast<int>(s2));
}

void EnsureWatchdogStarted();

void* __fastcall Hook_PxCreateBasePhysics(uint32_t version, void* foundation, const void* tolerancesScale, bool trackOutstandingAllocations, void* profileZoneManager) {
    EnsureWatchdogStarted();
    void* physics = g_origPxCreateBasePhysics(version, foundation, tolerancesScale, trackOutstandingAllocations, profileZoneManager);
    LogLine("PxCreateBasePhysics(version=0x%08X) -> %p", version, physics);
    if (physics != nullptr) {
        InstallPxPhysicsVtableHook(physics);
    }
    return physics;
}

void* __fastcall Hook_NxApexSDK_createScene(void* self, const uint8_t* apexSceneDesc) {
    g_cpuDispatcher.ensureStarted();
    const uint32_t sceneIndex = g_apexSceneCreateCount.fetch_add(1, std::memory_order_relaxed) + 1;

    if (apexSceneDesc == nullptr) {
        return g_origNxApexSDKCreateScene(self, apexSceneDesc);
    }

    alignas(16) uint8_t patchedDesc[0x40]{};
    std::memcpy(patchedDesc, apexSceneDesc, kNxApexSceneDescCopySize);

    const uint8_t origUseGpu = patchedDesc[kNxApexSceneDescUseGpuOffset];
    if (g_cfg.routeZeroPtxApexToCpu) {
        patchedDesc[kNxApexSceneDescUseGpuOffset] = 0;
    }

    LogLine("NxApexSDK::createScene #%u(self=%p, pxScene=%p): useGpu(+0x1B) %u -> %u",
            sceneIndex,
            self,
            *reinterpret_cast<void* const*>(patchedDesc + 0x08),
            static_cast<unsigned>(origUseGpu),
            static_cast<unsigned>(patchedDesc[kNxApexSceneDescUseGpuOffset]));

    return g_origNxApexSDKCreateScene(self, patchedDesc);
}

void InstallNxApexSdkVtableHook(void* apexSdk) {
    if (apexSdk == nullptr) {
        return;
    }
    bool expected = false;
    if (!g_apexCreateSceneHooked.compare_exchange_strong(expected, true)) {
        return;
    }
    void** vtable = *reinterpret_cast<void***>(apexSdk);
    void* target = vtable[kNxApexSDKCreateSceneSlot];
    const MH_STATUS s1 = MH_CreateHook(target, reinterpret_cast<void*>(&Hook_NxApexSDK_createScene), reinterpret_cast<void**>(&g_origNxApexSDKCreateScene));
    const MH_STATUS s2 = (s1 == MH_OK) ? MH_EnableHook(target) : s1;
    LogLine("Hooked NxApexSDK::createScene slot %u (+0x08) at %p (MH status=%d).",
            kNxApexSDKCreateSceneSlot, target, static_cast<int>(s2));
}

void* __fastcall Hook_NxCreateApexSDK(const void* desc, void* errorCode, uint32_t sdkVersion) {
    void* sdk = g_origNxCreateApexSDK(desc, errorCode, sdkVersion);
    LogLine("NxCreateApexSDK(version=0x%08X) -> %p", sdkVersion, sdk);
    if (sdk != nullptr) {
        InstallNxApexSdkVtableHook(sdk);
    }
    return sdk;
}

int __fastcall Hook_usingDedicatedPhysXGpuDLL() {
    return 1;
}

int __fastcall Hook_cuDeviceComputeCapability(int* major, int* minor, int dev) {
    const int res = g_origCuDeviceComputeCapability(major, minor, dev);
    if (res == kCudaSuccess && major != nullptr && minor != nullptr && g_cfg.clampCudaComputeCapability) {
        if (*major > 5 || (*major == 5 && *minor > 2)) {
            *major = 5;
            *minor = 2;
        }
    }
    return res;
}

int __fastcall Hook_cuDeviceGetAttribute(int* pi, int attrib, int dev) {
    const int res = g_origCuDeviceGetAttribute(pi, attrib, dev);
    if (res == kCudaSuccess && pi != nullptr && g_cfg.clampCudaComputeCapability) {
        if (attrib == kCuDeviceAttrCcMajor) {
            if (*pi > 5) {
                *pi = 5;
            }
        } else if (attrib == kCuDeviceAttrCcMinor) {
            int realMajor = 0;
            if (g_origCuDeviceGetAttribute(&realMajor, kCuDeviceAttrCcMajor, dev) == kCudaSuccess) {
                if (realMajor > 5 || (realMajor == 5 && *pi > 2)) {
                    *pi = 2;
                }
            } else if (*pi > 2) {
                *pi = 2;
            }
        }
    }
    return res;
}

// ---------------------------------------------------------------------------
// CUDA / FleX Stability & Flight Recorder
// ---------------------------------------------------------------------------
using CUcontext = void*;
using CUstream = void*;
using CUevent = void*;
using CUdevice = int;
using CUdeviceptr = uint64_t;
using CUtexObject = uint64_t;

constexpr int kCudaErrorNotReady = 600;
constexpr unsigned int kCuStreamNonBlocking = 1u;
constexpr unsigned int kCuEventDisableTiming = 2u;
constexpr unsigned int kCuMemHostAllocPortable = 1u;

constexpr size_t kStagingSegmentBytes = 1u << 20;
constexpr size_t kStagingSegments = 16u;
constexpr size_t kStagingTotalBytes = kStagingSegmentBytes * kStagingSegments;

using CuCtxCreate_v2_t = int (__fastcall*)(CUcontext* pctx, unsigned int flags, CUdevice dev);
using CuCtxDestroy_v2_t = int (__fastcall*)(CUcontext ctx);
using CuCtxDetach_t = int (__fastcall*)(CUcontext ctx);
using CuCtxGetCurrent_t = int (__fastcall*)(CUcontext* pctx);
using CuCtxSetCurrent_t = int (__fastcall*)(CUcontext ctx);
using CuCtxSynchronize_t = int (__fastcall*)();

using CuStreamCreate_t = int (__fastcall*)(CUstream* phStream, unsigned int Flags);
using CuStreamDestroy_v2_t = int (__fastcall*)(CUstream hStream);
using CuStreamQuery_t = int (__fastcall*)(CUstream hStream);
using CuStreamSynchronize_t = int (__fastcall*)(CUstream hStream);
using CuStreamWaitEvent_t = int (__fastcall*)(CUstream hStream, CUevent hEvent, unsigned int Flags);

using CuEventCreate_t = int (__fastcall*)(CUevent* phEvent, unsigned int Flags);
using CuEventDestroy_v2_t = int (__fastcall*)(CUevent hEvent);
using CuEventRecord_t = int (__fastcall*)(CUevent hEvent, CUstream hStream);
using CuEventQuery_t = int (__fastcall*)(CUevent hEvent);
using CuEventSynchronize_t = int (__fastcall*)(CUevent hEvent);

using CuMemHostAlloc_t = int (__fastcall*)(void** pp, size_t bytesize, unsigned int Flags);
using CuMemAllocHost_v2_t = int (__fastcall*)(void** pp, size_t bytesize);
using CuMemAlloc_v2_t = int (__fastcall*)(CUdeviceptr* dptr, size_t bytesize);
using CuMemFreeHost_t = int (__fastcall*)(void* p);
using CuMemFree_v2_t = int (__fastcall*)(CUdeviceptr dptr);
using CuModuleLoadData_t = int (__fastcall*)(void** module, const void* image);
using CuModuleLoadDataEx_t = int (__fastcall*)(void** module, const void* image, unsigned int numOptions, void* options, void** optionValues);
using CuModuleLoadFatBinary_t = int (__fastcall*)(void** module, const void* fatCubin);

using CuMemcpyHtoDAsync_v2_t = int (__fastcall*)(CUdeviceptr dstDevice, const void* srcHost, size_t ByteCount, CUstream hStream);
using CuMemcpyDtoHAsync_v2_t = int (__fastcall*)(void* dstHost, CUdeviceptr srcDevice, size_t ByteCount, CUstream hStream);
using CuMemcpyDtoDAsync_v2_t = int (__fastcall*)(CUdeviceptr dstDevice, CUdeviceptr srcDevice, size_t ByteCount, CUstream hStream);
using CuMemcpyAsync_t = int (__fastcall*)(CUdeviceptr dst, CUdeviceptr src, size_t ByteCount, CUstream hStream);
using CuMemcpyHtoD_v2_t = int (__fastcall*)(CUdeviceptr dstDevice, const void* srcHost, size_t ByteCount);
using CuMemcpyDtoH_v2_t = int (__fastcall*)(void* dstHost, CUdeviceptr srcDevice, size_t ByteCount);
using CuMemcpyDtoD_v2_t = int (__fastcall*)(CUdeviceptr dstDevice, CUdeviceptr srcDevice, size_t ByteCount);
using CuMemcpy_t = int (__fastcall*)(CUdeviceptr dst, CUdeviceptr src, size_t ByteCount);
using CuMemcpy3D_v2_t = int (__fastcall*)(const void* pCopy);

using CuMemsetD8Async_t = int (__fastcall*)(CUdeviceptr dstDevice, unsigned char uc, size_t N, CUstream hStream);
using CuMemsetD16Async_t = int (__fastcall*)(CUdeviceptr dstDevice, unsigned short us, size_t N, CUstream hStream);
using CuMemsetD32Async_t = int (__fastcall*)(CUdeviceptr dstDevice, unsigned int ui, size_t N, CUstream hStream);
using CuMemsetD8_v2_t = int (__fastcall*)(CUdeviceptr dstDevice, unsigned char uc, size_t N);
using CuMemsetD16_v2_t = int (__fastcall*)(CUdeviceptr dstDevice, unsigned short us, size_t N);
using CuMemsetD32_v2_t = int (__fastcall*)(CUdeviceptr dstDevice, unsigned int ui, size_t N);

using CuTexObjectCreate_t = int (__fastcall*)(CUtexObject* pTexObject, const void* pResDesc, const void* pTexDesc, const void* pResViewDesc);
using CuTexObjectDestroy_t = int (__fastcall*)(CUtexObject texObject);
using CuLaunchKernel_t = int (__fastcall*)(void* f, unsigned int gridDimX, unsigned int gridDimY, unsigned int gridDimZ,
                                           unsigned int blockDimX, unsigned int blockDimY, unsigned int blockDimZ,
                                           unsigned int sharedMemBytes, CUstream hStream, void** kernelParams, void** extra);

using FlexInit_t = int (__fastcall*)(int version, void* errorCallback);
using FlexUpdateSolver_t = void (__fastcall*)(void* solver, float dt, int substeps, void* timers);
using FlexFwd16_t = uint64_t (__fastcall*)(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                           uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
                                           uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12,
                                           uint64_t a13, uint64_t a14, uint64_t a15, uint64_t a16);

CuCtxCreate_v2_t g_origCuCtxCreate_v2 = nullptr;
CuCtxDestroy_v2_t g_origCuCtxDestroy_v2 = nullptr;
CuCtxDetach_t g_origCuCtxDetach = nullptr;
CuCtxGetCurrent_t g_origCuCtxGetCurrent = nullptr;
CuCtxSetCurrent_t g_origCuCtxSetCurrent = nullptr;
CuCtxSynchronize_t g_origCuCtxSynchronize = nullptr;

CuStreamCreate_t g_origCuStreamCreate = nullptr;
CuStreamDestroy_v2_t g_origCuStreamDestroy_v2 = nullptr;
CuStreamQuery_t g_origCuStreamQuery = nullptr;
CuStreamSynchronize_t g_origCuStreamSynchronize = nullptr;
CuStreamWaitEvent_t g_origCuStreamWaitEvent = nullptr;

CuEventCreate_t g_origCuEventCreate = nullptr;
CuEventDestroy_v2_t g_origCuEventDestroy_v2 = nullptr;
CuEventRecord_t g_origCuEventRecord = nullptr;
CuEventQuery_t g_origCuEventQuery = nullptr;
CuEventSynchronize_t g_origCuEventSynchronize = nullptr;

CuMemHostAlloc_t g_origCuMemHostAlloc = nullptr;
CuMemAllocHost_v2_t g_origCuMemAllocHost_v2 = nullptr;
CuMemAlloc_v2_t g_origCuMemAlloc_v2 = nullptr;
CuMemFreeHost_t g_origCuMemFreeHost = nullptr;
CuMemFree_v2_t g_origCuMemFree_v2 = nullptr;
CuModuleLoadData_t g_origCuModuleLoadData = nullptr;
CuModuleLoadDataEx_t g_origCuModuleLoadDataEx = nullptr;
CuModuleLoadFatBinary_t g_origCuModuleLoadFatBinary = nullptr;

CuMemcpyHtoDAsync_v2_t g_origCuMemcpyHtoDAsync_v2 = nullptr;
CuMemcpyDtoHAsync_v2_t g_origCuMemcpyDtoHAsync_v2 = nullptr;
CuMemcpyDtoDAsync_v2_t g_origCuMemcpyDtoDAsync_v2 = nullptr;
CuMemcpyAsync_t g_origCuMemcpyAsync = nullptr;
CuMemcpyHtoD_v2_t g_origCuMemcpyHtoD_v2 = nullptr;
CuMemcpyDtoH_v2_t g_origCuMemcpyDtoH_v2 = nullptr;
CuMemcpyDtoD_v2_t g_origCuMemcpyDtoD_v2 = nullptr;
CuMemcpy_t g_origCuMemcpy = nullptr;
CuMemcpy3D_v2_t g_origCuMemcpy3D_v2 = nullptr;

CuMemsetD8Async_t g_origCuMemsetD8Async = nullptr;
CuMemsetD16Async_t g_origCuMemsetD16Async = nullptr;
CuMemsetD32Async_t g_origCuMemsetD32Async = nullptr;
CuMemsetD8_v2_t g_origCuMemsetD8_v2 = nullptr;
CuMemsetD16_v2_t g_origCuMemsetD16_v2 = nullptr;
CuMemsetD32_v2_t g_origCuMemsetD32_v2 = nullptr;

CuTexObjectCreate_t g_origCuTexObjectCreate = nullptr;
CuTexObjectDestroy_t g_origCuTexObjectDestroy = nullptr;
CuLaunchKernel_t g_origCuLaunchKernel = nullptr;

FlexInit_t g_origFlexInit = nullptr;
FlexUpdateSolver_t g_origFlexUpdateSolver = nullptr;
FlexFwd16_t g_origFlexSetConvexes = nullptr;
FlexFwd16_t g_origFlexSetTriangles = nullptr;
FlexFwd16_t g_origFlexDestroySolver = nullptr;
FlexFwd16_t g_origFlexShutdown = nullptr;

std::atomic<HMODULE> g_hModPhysX3Gpu{nullptr};
std::atomic<HMODULE> g_hModCudart55{nullptr};
std::atomic<HMODULE> g_hModDebris{nullptr};
std::atomic<bool> g_debrisHooked{false};

std::atomic<CUcontext> g_physxGpuCtx{nullptr};
std::atomic<CUcontext> g_flexCtx{nullptr};
std::atomic<CUstream> g_flexStream{nullptr};

// Strict lock hierarchy:
// 1. g_flexResLock -> 2. g_stagingLock -> 3. g_deferLock -> 4. g_pinnedMapLock -> 5. g_hipSubmitLock
SRWLOCK g_flexResLock = SRWLOCK_INIT;
SRWLOCK g_stagingLock = SRWLOCK_INIT;
SRWLOCK g_deferLock = SRWLOCK_INIT;
SRWLOCK g_pinnedMapLock = SRWLOCK_INIT;
SRWLOCK g_hipSubmitLock = SRWLOCK_INIT;
SRWLOCK g_moduleLoadLock = SRWLOCK_INIT;

struct ScopedHipSubmitLock {
    bool locked = false;
    ScopedHipSubmitLock() {
        if (g_cfg.serializeHipSubmissions) {
            AcquireSRWLockExclusive(&g_hipSubmitLock);
            locked = true;
        }
    }
    ~ScopedHipSubmitLock() {
        if (locked) {
            ReleaseSRWLockExclusive(&g_hipSubmitLock);
        }
    }
    ScopedHipSubmitLock(const ScopedHipSubmitLock&) = delete;
    ScopedHipSubmitLock& operator=(const ScopedHipSubmitLock&) = delete;
};

struct PinnedRange {
    uintptr_t base;
    size_t size;
};
std::vector<PinnedRange> g_pinnedRanges;

std::atomic<bool> g_stagingReady{false};
bool g_stagingInitFailed = false;
void* g_stagingBase = nullptr;
CUevent g_segEvents[kStagingSegments]{};
bool g_segBusy[kStagingSegments]{};
size_t g_stagingCurSeg = 0;
size_t g_stagingSegOffset = 0;

struct DeferredFreeBatch {
    CUevent event = nullptr;
    bool hasPendingWork = false;
    bool needsWait = false;
    std::vector<CUtexObject> texObjs;
    std::vector<CUdeviceptr> devPtrs;
};
DeferredFreeBatch g_openBatch;
std::deque<DeferredFreeBatch> g_sealedBatches;
std::vector<CUevent> g_eventPool;
std::atomic<bool> g_flexWorkSinceLastSeal{false};

std::atomic<uint64_t> g_statStagedHtoDCount{0};
std::atomic<uint64_t> g_statStagedHtoDBytes{0};
std::atomic<uint64_t> g_statDeferredTexFreed{0};
std::atomic<uint64_t> g_statDeferredMemFreed{0};
std::atomic<uint64_t> g_statStreamsUpgraded{0};
std::atomic<uint64_t> g_statCtxStackSkips{0};
std::atomic<uint64_t> g_statCudaErrors{0};

void NoteCudaResult(const char* api, int res) {
    if (res != kCudaSuccess && res != kCudaErrorNotReady) {
        const uint64_t n = g_statCudaErrors.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 16u) {
            LogLine("[FLEX-FIX WARN] %s returned CUresult=%d (#%llu)", api, res, static_cast<unsigned long long>(n));
        }
    }
}

// CudaFlightRecorder (128-entry lock-free ring + lazy watchdog)
struct FlightRecord {
    std::atomic<uint64_t> seq{0};
    DWORD tid = 0;
    const char* api = nullptr;
    int64_t enterQpc = 0;
    std::atomic<int64_t> leaveQpc{0};
    uint64_t arg0 = 0;
    uint64_t arg1 = 0;
    uint64_t extra = 0;
};

struct FlightSnapshot {
    uint64_t seq = 0;
    DWORD tid = 0;
    const char* api = nullptr;
    int64_t enterQpc = 0;
    int64_t leaveQpc = 0;
    uint64_t arg0 = 0;
    uint64_t arg1 = 0;
    uint64_t extra = 0;
};

constexpr size_t kFlightRingSize = 2048u;
FlightRecord g_flightRing[kFlightRingSize]{};
std::atomic<uint64_t> g_flightSeq{0};
std::atomic<bool> g_watchdogStarted{false};
HANDLE g_watchdogStopEvent = nullptr;
HANDLE g_watchdogThread = nullptr;
uint64_t g_lastStallDumpSeq = 0;

struct ActiveCallLevel {
    std::atomic<uint64_t> seq{0};
    const char* api = nullptr;
    int64_t enterQpc = 0;
    uint64_t arg0 = 0;
    uint64_t arg1 = 0;
    uint64_t extra = 0;
};
struct ActiveThreadSlot {
    std::atomic<DWORD> tid{0};
    ActiveCallLevel levels[2]; // [0] = outer (e.g. flexUpdateSolver), [1] = inner (e.g. cuEventSynchronize)
};
constexpr size_t kMaxTrackedThreads = 64u;
ActiveThreadSlot g_activeThreads[kMaxTrackedThreads]{};

thread_local int t_flightDepth = 0;
thread_local ActiveThreadSlot* t_threadSlot = nullptr;
thread_local bool t_threadSlotTried = false;

ActiveThreadSlot* GetOrClaimThreadSlot() {
    if (t_threadSlot != nullptr || t_threadSlotTried) {
        return t_threadSlot;
    }
    t_threadSlotTried = true;
    const DWORD curTid = GetCurrentThreadId();
    for (size_t i = 0; i < kMaxTrackedThreads; ++i) {
        DWORD expected = 0;
        if (g_activeThreads[i].tid.compare_exchange_strong(expected, curTid, std::memory_order_acq_rel)) {
            t_threadSlot = &g_activeThreads[i];
            return t_threadSlot;
        }
    }
    return nullptr;
}

struct FlightScope {
    uint64_t seq = 0;
    int trackedLevel = -1;
    FlightScope(const char* api, uint64_t arg0, uint64_t arg1, uint64_t extra) {
        if (!g_cfg.cudaFlightRecorder) {
            return;
        }
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        seq = g_flightSeq.fetch_add(1, std::memory_order_relaxed) + 1;
        FlightRecord& rec = g_flightRing[seq & (kFlightRingSize - 1u)];
        rec.seq.store(0, std::memory_order_relaxed);
        rec.leaveQpc.store(0, std::memory_order_relaxed);
        rec.tid = GetCurrentThreadId();
        rec.api = api;
        rec.enterQpc = qpc.QuadPart;
        rec.arg0 = arg0;
        rec.arg1 = arg1;
        rec.extra = extra;
        rec.seq.store(seq, std::memory_order_release);

        ActiveThreadSlot* slot = GetOrClaimThreadSlot();
        if (slot != nullptr && t_flightDepth < 2) {
            trackedLevel = t_flightDepth;
            ++t_flightDepth;
            ActiveCallLevel& lvl = slot->levels[trackedLevel];
            lvl.seq.store(0, std::memory_order_relaxed);
            lvl.api = api;
            lvl.enterQpc = qpc.QuadPart;
            lvl.arg0 = arg0;
            lvl.arg1 = arg1;
            lvl.extra = extra;
            lvl.seq.store(seq, std::memory_order_release);
        }
    }
    ~FlightScope() {
        if (seq != 0) {
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            g_flightRing[seq & (kFlightRingSize - 1u)].leaveQpc.store(qpc.QuadPart, std::memory_order_release);
        }
        if (trackedLevel >= 0 && t_threadSlot != nullptr) {
            t_threadSlot->levels[trackedLevel].seq.store(0, std::memory_order_release);
            --t_flightDepth;
        }
    }
    FlightScope(const FlightScope&) = delete;
    FlightScope& operator=(const FlightScope&) = delete;
};

void LogFlexFixSummary(const char* tag) {
    LogLine("%s stagedHtoD=%llu stagedBytes=%llu deferredTexFreed=%llu deferredMemFreed=%llu streamsUpgraded=%llu ctxStackSkips=%llu cudaErrors=%llu",
            tag,
            static_cast<unsigned long long>(g_statStagedHtoDCount.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_statStagedHtoDBytes.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_statDeferredTexFreed.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_statDeferredMemFreed.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_statStreamsUpgraded.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_statCtxStackSkips.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_statCudaErrors.load(std::memory_order_relaxed)));
}

DWORD WINAPI WatchdogThreadProc(LPVOID) {
    LARGE_INTEGER freqLi{};
    QueryPerformanceFrequency(&freqLi);
    const double qpcFreq = (freqLi.QuadPart > 0) ? static_cast<double>(freqLi.QuadPart) : 10000000.0;
    LARGE_INTEGER lastSummary{};
    QueryPerformanceCounter(&lastSummary);

    while (WaitForSingleObject(g_watchdogStopEvent, 500) == WAIT_TIMEOUT) {
        LARGE_INTEGER nowLi{};
        QueryPerformanceCounter(&nowLi);
        const int64_t nowQpc = nowLi.QuadPart;

        uint64_t maxSeq = 0;
        bool activeStallFound = false;
        DWORD activeStallTid = 0;
        uint64_t activeStallSeq = 0;
        const char* outerApi = "(none)";
        double outerAge = 0.0;
        uint64_t outerArg0 = 0;
        uint64_t outerArg1 = 0;
        const char* innerApi = "(none/unhooked)";
        double innerAge = 0.0;
        uint64_t innerArg0 = 0;
        uint64_t innerArg1 = 0;

        for (size_t i = 0; i < kMaxTrackedThreads; ++i) {
            const DWORD tid = g_activeThreads[i].tid.load(std::memory_order_acquire);
            if (tid == 0) {
                continue;
            }
            const ActiveCallLevel& lvl0 = g_activeThreads[i].levels[0];
            const ActiveCallLevel& lvl1 = g_activeThreads[i].levels[1];
            const uint64_t s0 = lvl0.seq.load(std::memory_order_acquire);
            const uint64_t s1 = lvl1.seq.load(std::memory_order_acquire);
            if (s0 > maxSeq) maxSeq = s0;
            if (s1 > maxSeq) maxSeq = s1;

            const double age0 = (s0 != 0 && lvl0.enterQpc != 0) ? (static_cast<double>(nowQpc - lvl0.enterQpc) / qpcFreq) : 0.0;
            const double age1 = (s1 != 0 && lvl1.enterQpc != 0) ? (static_cast<double>(nowQpc - lvl1.enterQpc) / qpcFreq) : 0.0;

            const bool hit0 = (s0 != 0 && age0 > 2.5 && s0 > g_lastStallDumpSeq);
            const bool hit1 = (s1 != 0 && age1 > 2.5 && s1 > g_lastStallDumpSeq);
            if (!activeStallFound && (hit0 || hit1)) {
                activeStallFound = true;
                activeStallTid = tid;
                activeStallSeq = (s1 > s0) ? s1 : s0;
                if (s0 != 0) {
                    outerApi = lvl0.api ? lvl0.api : "?";
                    outerAge = age0;
                    outerArg0 = lvl0.arg0;
                    outerArg1 = lvl0.arg1;
                }
                if (s1 != 0) {
                    innerApi = lvl1.api ? lvl1.api : "?";
                    innerAge = age1;
                    innerArg0 = lvl1.arg0;
                    innerArg1 = lvl1.arg1;
                }
            }
        }

        bool stallFound = false;
        FlightSnapshot stallSnap{};

        for (size_t i = 0; i < kFlightRingSize; ++i) {
            const FlightRecord& r = g_flightRing[i];
            const uint64_t seq = r.seq.load(std::memory_order_acquire);
            if (seq == 0) {
                continue;
            }
            if (seq > maxSeq) {
                maxSeq = seq;
            }
            if (!activeStallFound && !stallFound) {
                const int64_t leave = r.leaveQpc.load(std::memory_order_acquire);
                if (r.enterQpc != 0 && leave == 0 && seq > g_lastStallDumpSeq) {
                    const double ageSec = static_cast<double>(nowQpc - r.enterQpc) / qpcFreq;
                    if (ageSec > 2.5) {
                        stallFound = true;
                        stallSnap.seq = seq;
                        stallSnap.tid = r.tid;
                        stallSnap.api = r.api;
                        stallSnap.enterQpc = r.enterQpc;
                        stallSnap.leaveQpc = leave;
                        stallSnap.arg0 = r.arg0;
                        stallSnap.arg1 = r.arg1;
                        stallSnap.extra = r.extra;
                    }
                }
            }
        }

        if (activeStallFound || stallFound) {
            g_lastStallDumpSeq = (maxSeq >= activeStallSeq) ? maxSeq : activeStallSeq;
            if (activeStallFound) {
                LogLine("[FLIGHT-WATCHDOG] STALL DETECTED (active-slot): tid=%lu outer=%s(age=%.3fs,arg0=0x%llX,arg1=0x%llX) inner=%s(age=%.3fs,arg0=0x%llX,arg1=0x%llX)",
                        static_cast<unsigned long>(activeStallTid),
                        outerApi, outerAge,
                        static_cast<unsigned long long>(outerArg0),
                        static_cast<unsigned long long>(outerArg1),
                        innerApi, innerAge,
                        static_cast<unsigned long long>(innerArg0),
                        static_cast<unsigned long long>(innerArg1));
            } else {
                const double ageSec = static_cast<double>(nowQpc - stallSnap.enterQpc) / qpcFreq;
                LogLine("[FLIGHT-WATCHDOG] STALL DETECTED: api=%s tid=%lu age=%.3fs seq=%llu arg0=0x%llX arg1=0x%llX extra=0x%llX",
                        stallSnap.api ? stallSnap.api : "?",
                        static_cast<unsigned long>(stallSnap.tid),
                        ageSec,
                        static_cast<unsigned long long>(stallSnap.seq),
                        static_cast<unsigned long long>(stallSnap.arg0),
                        static_cast<unsigned long long>(stallSnap.arg1),
                        static_cast<unsigned long long>(stallSnap.extra));
            }

            std::vector<FlightSnapshot> snaps;
            snaps.reserve(kFlightRingSize);
            for (size_t i = 0; i < kFlightRingSize; ++i) {
                const FlightRecord& r = g_flightRing[i];
                const uint64_t seq = r.seq.load(std::memory_order_acquire);
                if (seq == 0) {
                    continue;
                }
                FlightSnapshot s{};
                s.seq = seq;
                s.tid = r.tid;
                s.api = r.api;
                s.enterQpc = r.enterQpc;
                s.leaveQpc = r.leaveQpc.load(std::memory_order_acquire);
                s.arg0 = r.arg0;
                s.arg1 = r.arg1;
                s.extra = r.extra;
                snaps.push_back(s);
            }
            std::sort(snaps.begin(), snaps.end(), [](const FlightSnapshot& a, const FlightSnapshot& b) {
                return a.seq < b.seq;
            });

            if (activeStallFound) {
                std::vector<const FlightSnapshot*> tidSnaps;
                tidSnaps.reserve(64);
                for (const FlightSnapshot& s : snaps) {
                    if (s.tid == activeStallTid) {
                        tidSnaps.push_back(&s);
                    }
                }
                const size_t tidStart = (tidSnaps.size() > 64u) ? (tidSnaps.size() - 64u) : 0u;
                for (size_t idx = tidStart; idx < tidSnaps.size(); ++idx) {
                    const FlightSnapshot& s = *tidSnaps[idx];
                    const double durMs = (s.leaveQpc > 0)
                        ? (static_cast<double>(s.leaveQpc - s.enterQpc) * 1000.0 / qpcFreq)
                        : (static_cast<double>(nowQpc - s.enterQpc) * 1000.0 / qpcFreq);
                    LogLine("[FLIGHT-WATCHDOG]   [tid] seq=%llu tid=%lu api=%s %s=%.3fms arg0=0x%llX arg1=0x%llX extra=0x%llX",
                            static_cast<unsigned long long>(s.seq),
                            static_cast<unsigned long>(s.tid),
                            s.api ? s.api : "?",
                            (s.leaveQpc > 0) ? "dur" : "INFLIGHT",
                            durMs,
                            static_cast<unsigned long long>(s.arg0),
                            static_cast<unsigned long long>(s.arg1),
                            static_cast<unsigned long long>(s.extra));
                }
                const size_t globalStart = (snaps.size() > 32u) ? (snaps.size() - 32u) : 0u;
                for (size_t idx = globalStart; idx < snaps.size(); ++idx) {
                    const FlightSnapshot& s = snaps[idx];
                    const double durMs = (s.leaveQpc > 0)
                        ? (static_cast<double>(s.leaveQpc - s.enterQpc) * 1000.0 / qpcFreq)
                        : (static_cast<double>(nowQpc - s.enterQpc) * 1000.0 / qpcFreq);
                    LogLine("[FLIGHT-WATCHDOG]   [global] seq=%llu tid=%lu api=%s %s=%.3fms arg0=0x%llX arg1=0x%llX extra=0x%llX",
                            static_cast<unsigned long long>(s.seq),
                            static_cast<unsigned long>(s.tid),
                            s.api ? s.api : "?",
                            (s.leaveQpc > 0) ? "dur" : "INFLIGHT",
                            durMs,
                            static_cast<unsigned long long>(s.arg0),
                            static_cast<unsigned long long>(s.arg1),
                            static_cast<unsigned long long>(s.extra));
                }
            } else {
                for (const FlightSnapshot& s : snaps) {
                    const double durMs = (s.leaveQpc > 0)
                        ? (static_cast<double>(s.leaveQpc - s.enterQpc) * 1000.0 / qpcFreq)
                        : (static_cast<double>(nowQpc - s.enterQpc) * 1000.0 / qpcFreq);
                    LogLine("[FLIGHT-WATCHDOG]   seq=%llu tid=%lu api=%s %s=%.3fms arg0=0x%llX arg1=0x%llX extra=0x%llX",
                            static_cast<unsigned long long>(s.seq),
                            static_cast<unsigned long>(s.tid),
                            s.api ? s.api : "?",
                            (s.leaveQpc > 0) ? "dur" : "INFLIGHT",
                            durMs,
                            static_cast<unsigned long long>(s.arg0),
                            static_cast<unsigned long long>(s.arg1),
                            static_cast<unsigned long long>(s.extra));
                }
            }
            LogFlexFixSummary("[FLEX-FIX SUMMARY]");
            FlushLog();
        }

        if (static_cast<double>(nowQpc - lastSummary.QuadPart) / qpcFreq >= 30.0) {
            lastSummary = nowLi;
            LogFlexFixSummary("[FLEX-FIX SUMMARY]");
            FlushLog();
        }
    }
    return 0;
}

void EnsureWatchdogStarted() {
    if (!g_cfg.cudaFlightRecorder || !g_cfg.enableLog) {
        return;
    }
    bool expected = false;
    if (!g_watchdogStarted.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    g_watchdogStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_watchdogStopEvent == nullptr) {
        return;
    }
    g_watchdogThread = CreateThread(nullptr, 0, &WatchdogThreadProc, nullptr, 0, nullptr);
    if (g_watchdogThread == nullptr) {
        CloseHandle(g_watchdogStopEvent);
        g_watchdogStopEvent = nullptr;
    }
}

void StopWatchdog(bool processTerminating) {
    if (g_watchdogStopEvent != nullptr) {
        SetEvent(g_watchdogStopEvent);
    }
    if (!processTerminating && g_watchdogThread != nullptr) {
        WaitForSingleObject(g_watchdogThread, 2000);
        CloseHandle(g_watchdogThread);
        g_watchdogThread = nullptr;
    }
    if (!processTerminating && g_watchdogStopEvent != nullptr) {
        CloseHandle(g_watchdogStopEvent);
        g_watchdogStopEvent = nullptr;
    }
}

void RegisterPinnedRange(const void* ptr, size_t bytes) {
    if (ptr == nullptr || bytes == 0) {
        return;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(ptr);
    AcquireSRWLockExclusive(&g_pinnedMapLock);
    g_pinnedRanges.push_back(PinnedRange{base, bytes});
    ReleaseSRWLockExclusive(&g_pinnedMapLock);
}

void UnregisterPinnedRange(const void* ptr) {
    if (ptr == nullptr) {
        return;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(ptr);
    AcquireSRWLockExclusive(&g_pinnedMapLock);
    for (size_t i = 0; i < g_pinnedRanges.size(); ++i) {
        if (g_pinnedRanges[i].base == base) {
            g_pinnedRanges[i] = g_pinnedRanges.back();
            g_pinnedRanges.pop_back();
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_pinnedMapLock);
}

bool IsPinnedHostRange(const void* ptr, size_t bytes) {
    if (ptr == nullptr || bytes == 0) {
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t addrEnd = addr + bytes;
    if (addrEnd < addr) {
        return false;
    }
    bool found = false;
    AcquireSRWLockShared(&g_pinnedMapLock);
    for (const PinnedRange& r : g_pinnedRanges) {
        const uintptr_t rEnd = r.base + r.size;
        if (rEnd >= r.base && addr >= r.base && addrEnd <= rEnd) {
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_pinnedMapLock);
    return found;
}

bool IsFlexContextActive() {
    if (g_origCuCtxGetCurrent == nullptr) {
        return false;
    }
    const CUcontext flex = g_flexCtx.load(std::memory_order_acquire);
    if (flex == nullptr) {
        return false;
    }
    CUcontext cur = nullptr;
    if (g_origCuCtxGetCurrent(&cur) != kCudaSuccess || cur == nullptr) {
        return false;
    }
    return cur == flex;
}

CUstream EnsureFlexStream() {
    if (CUstream s = g_flexStream.load(std::memory_order_acquire)) {
        return s;
    }
    if (g_origCuStreamCreate == nullptr) {
        return nullptr;
    }
    AcquireSRWLockExclusive(&g_flexResLock);
    CUstream s = g_flexStream.load(std::memory_order_relaxed);
    if (s == nullptr) {
        CUstream created = nullptr;
        if (g_origCuStreamCreate(&created, kCuStreamNonBlocking) == kCudaSuccess && created != nullptr) {
            g_flexStream.store(created, std::memory_order_release);
            s = created;
            LogLine("[FLEX-FIX] Created dedicated non-blocking FleX stream=%p", created);
        }
    }
    ReleaseSRWLockExclusive(&g_flexResLock);
    return s;
}

CUstream ResolveEffectiveStream(CUstream hStream) {
    if (g_cfg.isolateNullAndDefaultStreams && hStream == nullptr && IsFlexContextActive()) {
        if (CUstream fs = EnsureFlexStream()) {
            return fs;
        }
    }
    return hStream;
}

bool EnsureStagingReady() {
    if (g_stagingReady.load(std::memory_order_acquire)) {
        return true;
    }
    if (g_origCuMemHostAlloc == nullptr || g_origCuEventCreate == nullptr || g_origCuEventRecord == nullptr || g_origCuEventSynchronize == nullptr) {
        return false;
    }
    AcquireSRWLockExclusive(&g_flexResLock);
    if (!g_stagingReady.load(std::memory_order_relaxed) && !g_stagingInitFailed) {
        void* base = nullptr;
        int res = g_origCuMemHostAlloc(&base, kStagingTotalBytes, kCuMemHostAllocPortable);
        if (res != kCudaSuccess || base == nullptr) {
            base = nullptr;
            res = g_origCuMemHostAlloc(&base, kStagingTotalBytes, 0);
        }
        if (res == kCudaSuccess && base != nullptr) {
            bool eventsOk = true;
            for (size_t i = 0; i < kStagingSegments; ++i) {
                g_segEvents[i] = nullptr;
                g_segBusy[i] = false;
                if (g_origCuEventCreate(&g_segEvents[i], kCuEventDisableTiming) != kCudaSuccess || g_segEvents[i] == nullptr) {
                    eventsOk = false;
                    break;
                }
            }
            if (eventsOk) {
                g_stagingBase = base;
                g_stagingCurSeg = 0;
                g_stagingSegOffset = 0;
                RegisterPinnedRange(base, kStagingTotalBytes);
                g_stagingReady.store(true, std::memory_order_release);
                LogLine("[FLEX-FIX] Allocated 16 MB pinned staging ring at %p", base);
            } else {
                for (size_t i = 0; i < kStagingSegments; ++i) {
                    if (g_segEvents[i] != nullptr && g_origCuEventDestroy_v2 != nullptr) {
                        g_origCuEventDestroy_v2(g_segEvents[i]);
                    }
                    g_segEvents[i] = nullptr;
                }
                if (g_origCuMemFreeHost != nullptr) {
                    g_origCuMemFreeHost(base);
                }
                g_stagingInitFailed = true;
                LogLine("[FLEX-FIX] Failed to create staging ring events; falling back to direct HtoD");
            }
        } else {
            g_stagingInitFailed = true;
            LogLine("[FLEX-FIX] Failed to allocate 16 MB pinned staging ring (res=%d); falling back to direct HtoD", res);
        }
    }
    const bool ready = g_stagingReady.load(std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_flexResLock);
    return ready;
}

int StageHtoDAsyncChunked(CUdeviceptr dstDevice, const void* srcHost, size_t byteCount, CUstream effStream) {
    if (!EnsureStagingReady()) {
        ScopedHipSubmitLock hipLock;
        return g_origCuMemcpyHtoDAsync_v2(dstDevice, srcHost, byteCount, effStream);
    }

    int finalRes = kCudaSuccess;
    AcquireSRWLockExclusive(&g_stagingLock);
    if (g_stagingBase == nullptr) {
        ReleaseSRWLockExclusive(&g_stagingLock);
        ScopedHipSubmitLock hipLock;
        return g_origCuMemcpyHtoDAsync_v2(dstDevice, srcHost, byteCount, effStream);
    }

    size_t offset = 0;
    while (offset < byteCount) {
        const size_t remaining = byteCount - offset;
        const size_t chunk = (remaining < kStagingSegmentBytes) ? remaining : kStagingSegmentBytes;
        size_t aligned = (g_stagingSegOffset + 255u) & ~size_t(255u);
        if (aligned + chunk > kStagingSegmentBytes) {
            {
                ScopedHipSubmitLock hipLock;
                g_origCuEventRecord(g_segEvents[g_stagingCurSeg], effStream);
            }
            g_segBusy[g_stagingCurSeg] = true;
            g_stagingCurSeg = (g_stagingCurSeg + 1u) % kStagingSegments;
            g_stagingSegOffset = 0;
            aligned = 0;
            if (g_segBusy[g_stagingCurSeg]) {
                g_origCuEventSynchronize(g_segEvents[g_stagingCurSeg]);
                g_segBusy[g_stagingCurSeg] = false;
            }
        }
        uint8_t* slice = static_cast<uint8_t*>(g_stagingBase) + (g_stagingCurSeg * kStagingSegmentBytes) + aligned;
        std::memcpy(slice, static_cast<const uint8_t*>(srcHost) + offset, chunk);
        g_stagingSegOffset = aligned + chunk;

        int res = kCudaSuccess;
        {
            ScopedHipSubmitLock hipLock;
            res = g_origCuMemcpyHtoDAsync_v2(dstDevice + offset, slice, chunk, effStream);
        }
        if (res != kCudaSuccess) {
            finalRes = res;
            break;
        }
        offset += chunk;
    }
    ReleaseSRWLockExclusive(&g_stagingLock);

    if (finalRes == kCudaSuccess) {
        g_statStagedHtoDCount.fetch_add(1, std::memory_order_relaxed);
        g_statStagedHtoDBytes.fetch_add(byteCount, std::memory_order_relaxed);
    }
    return finalRes;
}

CUevent AcquirePooledEventLocked() {
    if (!g_eventPool.empty()) {
        CUevent ev = g_eventPool.back();
        g_eventPool.pop_back();
        return ev;
    }
    CUevent ev = nullptr;
    if (g_origCuEventCreate != nullptr) {
        g_origCuEventCreate(&ev, kCuEventDisableTiming);
    }
    return ev;
}

void SealCurrentBatchLocked(CUstream effStream) {
    if (g_openBatch.texObjs.empty() && g_openBatch.devPtrs.empty()) {
        return;
    }
    CUevent ev = AcquirePooledEventLocked();
    if (ev == nullptr) {
        return;
    }
    int recRes = kCudaSuccess;
    {
        ScopedHipSubmitLock hipLock;
        recRes = g_origCuEventRecord(ev, effStream);
    }
    if (recRes != kCudaSuccess) {
        if (g_origCuEventDestroy_v2 != nullptr) {
            g_origCuEventDestroy_v2(ev);
        }
        return;
    }
    DeferredFreeBatch sealed;
    sealed.event = ev;
    sealed.hasPendingWork = g_flexWorkSinceLastSeal.exchange(false, std::memory_order_acq_rel);
    sealed.texObjs = std::move(g_openBatch.texObjs);
    sealed.devPtrs = std::move(g_openBatch.devPtrs);
    g_openBatch.texObjs.clear();
    g_openBatch.devPtrs.clear();
    g_sealedBatches.push_back(std::move(sealed));
}

void SealOpenDeferredBatchIfNonEmpty() {
    const CUstream effStream = ResolveEffectiveStream(nullptr);
    AcquireSRWLockExclusive(&g_deferLock);
    SealCurrentBatchLocked(effStream);
    ReleaseSRWLockExclusive(&g_deferLock);
}

void DrainDeferredFlexFrees(bool forceWait) {
    const CUstream effStream = forceWait ? ResolveEffectiveStream(nullptr) : nullptr;
    std::vector<DeferredFreeBatch> toFree;

    AcquireSRWLockExclusive(&g_deferLock);
    if (forceWait) {
        SealCurrentBatchLocked(effStream);
        while (!g_sealedBatches.empty()) {
            DeferredFreeBatch b = std::move(g_sealedBatches.front());
            g_sealedBatches.pop_front();
            b.needsWait = true;
            toFree.push_back(std::move(b));
        }
    } else {
        while (!g_sealedBatches.empty() && g_origCuEventQuery != nullptr &&
               g_origCuEventQuery(g_sealedBatches.front().event) == kCudaSuccess) {
            DeferredFreeBatch b = std::move(g_sealedBatches.front());
            g_sealedBatches.pop_front();
            b.needsWait = false;
            toFree.push_back(std::move(b));
        }
        size_t totalItems = 0;
        for (const DeferredFreeBatch& b : g_sealedBatches) {
            totalItems += b.texObjs.size() + b.devPtrs.size();
        }
        while (!g_sealedBatches.empty() && (g_sealedBatches.size() > 64u || totalItems > 512u)) {
            DeferredFreeBatch b = std::move(g_sealedBatches.front());
            g_sealedBatches.pop_front();
            totalItems -= (b.texObjs.size() + b.devPtrs.size());
            b.needsWait = true;
            toFree.push_back(std::move(b));
        }
    }
    ReleaseSRWLockExclusive(&g_deferLock);

    if (toFree.empty()) {
        return;
    }

    for (DeferredFreeBatch& b : toFree) {
        if ((forceWait || b.needsWait) && b.event != nullptr && g_origCuEventSynchronize != nullptr) {
            g_origCuEventSynchronize(b.event);
        }
        if (g_origCuTexObjectDestroy != nullptr) {
            for (CUtexObject tex : b.texObjs) {
                NoteCudaResult("cuTexObjectDestroy(deferred)", g_origCuTexObjectDestroy(tex));
                g_statDeferredTexFreed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (g_origCuMemFree_v2 != nullptr) {
            for (CUdeviceptr ptr : b.devPtrs) {
                NoteCudaResult("cuMemFree_v2(deferred)", g_origCuMemFree_v2(ptr));
                g_statDeferredMemFreed.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    AcquireSRWLockExclusive(&g_deferLock);
    for (DeferredFreeBatch& b : toFree) {
        if (b.event != nullptr) {
            if (g_eventPool.size() < 128u) {
                g_eventPool.push_back(b.event);
            } else if (g_origCuEventDestroy_v2 != nullptr) {
                g_origCuEventDestroy_v2(b.event);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_deferLock);
}

void TeardownFlexCudaResources(CUcontext ctx) {
    CUcontext prevCtx = nullptr;
    bool switchedCtx = false;
    if (g_origCuCtxGetCurrent != nullptr && g_origCuCtxSetCurrent != nullptr) {
        if (g_origCuCtxGetCurrent(&prevCtx) == kCudaSuccess && prevCtx != ctx) {
            if (g_origCuCtxSetCurrent(ctx) == kCudaSuccess) {
                switchedCtx = true;
            }
        }
    }

    if (CUstream fs = g_flexStream.load(std::memory_order_acquire)) {
        if (g_origCuStreamSynchronize != nullptr) {
            g_origCuStreamSynchronize(fs);
        }
    }

    DrainDeferredFlexFrees(true);

    AcquireSRWLockExclusive(&g_deferLock);
    for (CUevent ev : g_eventPool) {
        if (ev != nullptr && g_origCuEventDestroy_v2 != nullptr) {
            g_origCuEventDestroy_v2(ev);
        }
    }
    g_eventPool.clear();
    g_openBatch.texObjs.clear();
    g_openBatch.devPtrs.clear();
    ReleaseSRWLockExclusive(&g_deferLock);

    AcquireSRWLockExclusive(&g_flexResLock);
    AcquireSRWLockExclusive(&g_stagingLock);
    for (size_t i = 0; i < kStagingSegments; ++i) {
        if (g_segEvents[i] != nullptr && g_origCuEventDestroy_v2 != nullptr) {
            g_origCuEventDestroy_v2(g_segEvents[i]);
        }
        g_segEvents[i] = nullptr;
        g_segBusy[i] = false;
    }
    g_stagingCurSeg = 0;
    g_stagingSegOffset = 0;
    if (g_stagingBase != nullptr) {
        UnregisterPinnedRange(g_stagingBase);
        if (g_origCuMemFreeHost != nullptr) {
            g_origCuMemFreeHost(g_stagingBase);
        }
        g_stagingBase = nullptr;
    }
    g_stagingReady.store(false, std::memory_order_release);
    g_stagingInitFailed = false;
    ReleaseSRWLockExclusive(&g_stagingLock);

    if (CUstream fs = g_flexStream.exchange(nullptr, std::memory_order_acq_rel)) {
        if (g_origCuStreamDestroy_v2 != nullptr) {
            g_origCuStreamDestroy_v2(fs);
        }
    }
    CUcontext expected = ctx;
    g_flexCtx.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    ReleaseSRWLockExclusive(&g_flexResLock);

    if (switchedCtx && g_origCuCtxSetCurrent != nullptr) {
        g_origCuCtxSetCurrent(prevCtx);
    }
    LogLine("[FLEX-FIX] Torn down FleX CUDA resources for ctx=%p", ctx);
}

void RefreshTargetModules(HMODULE& hPxGpu, HMODULE& hCudart, HMODULE& hDebris) {
    hPxGpu = g_hModPhysX3Gpu.load(std::memory_order_acquire);
    if (hPxGpu == nullptr) {
        hPxGpu = GetModuleHandleW(L"PhysX3Gpu_x64.dll");
        if (hPxGpu != nullptr) {
            g_hModPhysX3Gpu.store(hPxGpu, std::memory_order_release);
        }
    }
    hCudart = g_hModCudart55.load(std::memory_order_acquire);
    if (hCudart == nullptr) {
        hCudart = GetModuleHandleW(L"cudart64_55.dll");
        if (hCudart != nullptr) {
            g_hModCudart55.store(hCudart, std::memory_order_release);
        }
    }
    hDebris = g_hModDebris.load(std::memory_order_acquire);
    if (hDebris == nullptr) {
        hDebris = GetModuleHandleW(L"GFSDK_DebrisRelease_x64.dll");
        if (hDebris != nullptr) {
            g_hModDebris.store(hDebris, std::memory_order_release);
        }
    }
}

void TryCaptureFlexContext(CUcontext candidate, const char* source) {
    if (candidate == nullptr) {
        return;
    }
    if (candidate == g_physxGpuCtx.load(std::memory_order_acquire)) {
        return;
    }
    const CUcontext prev = g_flexCtx.load(std::memory_order_acquire);
    if (prev != candidate) {
        g_flexCtx.store(candidate, std::memory_order_release);
        LogLine("[FLEX-FIX] Captured FleX CUDA context=%p via %s", candidate, source);
    }
}

void CaptureFlexContextIfUnset(const char* source) {
    if (g_flexCtx.load(std::memory_order_acquire) != nullptr || g_origCuCtxGetCurrent == nullptr) {
        return;
    }
    CUcontext cur = nullptr;
    if (g_origCuCtxGetCurrent(&cur) == kCudaSuccess && cur != nullptr) {
        TryCaptureFlexContext(cur, source);
    }
}

int __fastcall Hook_cuCtxCreate_v2(CUcontext* pctx, unsigned int flags, CUdevice dev) {
    EnsureWatchdogStarted();
    FlightScope flight("cuCtxCreate_v2", reinterpret_cast<uint64_t>(pctx), flags, static_cast<uint64_t>(dev));
    const int res = g_origCuCtxCreate_v2(pctx, flags, dev);
    if (res == kCudaSuccess && pctx != nullptr && *pctx != nullptr) {
        HMODULE callerMod = nullptr;
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(_ReturnAddress()),
            &callerMod);
        HMODULE hPxGpu = nullptr;
        HMODULE hCudart = nullptr;
        HMODULE hDebris = nullptr;
        RefreshTargetModules(hPxGpu, hCudart, hDebris);
        const wchar_t* callerLabel = L"unknown";
        wchar_t modPath[MAX_PATH]{};
        if (callerMod != nullptr && callerMod == hPxGpu) {
            callerLabel = L"PhysX3Gpu_x64.dll";
        } else if (callerMod != nullptr && callerMod == hCudart) {
            callerLabel = L"cudart64_55.dll";
        } else if (callerMod != nullptr && callerMod == hDebris) {
            callerLabel = L"GFSDK_DebrisRelease_x64.dll";
        } else if (callerMod != nullptr && GetModuleFileNameW(callerMod, modPath, MAX_PATH) > 0) {
            const wchar_t* slash = std::wcsrchr(modPath, L'\\');
            callerLabel = (slash != nullptr) ? (slash + 1) : modPath;
        }
        const char* role = "other-ignored";
        if (callerMod != nullptr && callerMod == hPxGpu) {
            g_physxGpuCtx.store(*pctx, std::memory_order_release);
            role = "physxGpu";
        } else if (callerMod != nullptr && (callerMod == hCudart || callerMod == hDebris)) {
            g_flexCtx.store(*pctx, std::memory_order_release);
            role = "flex-cudart55";
        }
        LogLine("[FLEX-FIX] cuCtxCreate_v2 caller=%ls ctx=%p flags=0x%X dev=%d role=%s",
                callerLabel, *pctx, flags, dev, role);
    }
    return res;
}

int __fastcall Hook_cuCtxDestroy_v2(CUcontext ctx) {
    FlightScope flight("cuCtxDestroy_v2", reinterpret_cast<uint64_t>(ctx), 0, 0);
    if (ctx != nullptr && ctx == g_flexCtx.load(std::memory_order_acquire)) {
        TeardownFlexCudaResources(ctx);
    }
    return g_origCuCtxDestroy_v2(ctx);
}

int __fastcall Hook_cuCtxDetach(CUcontext ctx) {
    FlightScope flight("cuCtxDetach", reinterpret_cast<uint64_t>(ctx), 0, 0);
    if (ctx != nullptr && ctx == g_flexCtx.load(std::memory_order_acquire)) {
        TeardownFlexCudaResources(ctx);
    }
    return g_origCuCtxDetach(ctx);
}

int __fastcall Hook_cuCtxSetCurrent(CUcontext ctx) {
    FlightScope flight("cuCtxSetCurrent", reinterpret_cast<uint64_t>(ctx), 0, 0);
    if (ctx != nullptr && g_flexCtx.load(std::memory_order_acquire) != ctx) {
        HMODULE callerMod = nullptr;
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(_ReturnAddress()),
            &callerMod);
        HMODULE hPxGpu = nullptr;
        HMODULE hCudart = nullptr;
        HMODULE hDebris = nullptr;
        RefreshTargetModules(hPxGpu, hCudart, hDebris);
        if (callerMod != nullptr && (callerMod == hCudart || callerMod == hDebris)) {
            TryCaptureFlexContext(ctx, "cuCtxSetCurrent(cudart64_55)");
        }
    }
    if (g_cfg.fixZludaCtxStackLeak && g_origCuCtxGetCurrent != nullptr) {
        CUcontext cur = nullptr;
        if (g_origCuCtxGetCurrent(&cur) == kCudaSuccess) {
            if (ctx != nullptr && cur == ctx) {
                g_statCtxStackSkips.fetch_add(1, std::memory_order_relaxed);
                return kCudaSuccess;
            }
            if (ctx == nullptr && cur == nullptr) {
                g_statCtxStackSkips.fetch_add(1, std::memory_order_relaxed);
                return kCudaSuccess;
            }
            if (ctx != nullptr && cur != nullptr && cur != ctx) {
                g_origCuCtxSetCurrent(nullptr);
            }
        }
    }
    return g_origCuCtxSetCurrent(ctx);
}

int __fastcall Hook_cuCtxSynchronize() {
    FlightScope flight("cuCtxSynchronize", 0, 0, 0);
    int res = kCudaSuccess;
    if (g_cfg.isolateNullAndDefaultStreams && IsFlexContextActive()) {
        if (CUstream fs = g_flexStream.load(std::memory_order_acquire)) {
            if (g_origCuStreamSynchronize != nullptr) {
                res = g_origCuStreamSynchronize(fs);
                NoteCudaResult("cuCtxSynchronize", res);
                return res;
            }
        }
    }
    res = g_origCuCtxSynchronize();
    NoteCudaResult("cuCtxSynchronize", res);
    return res;
}

int __fastcall Hook_cuStreamCreate(CUstream* phStream, unsigned int Flags) {
    FlightScope flight("cuStreamCreate", reinterpret_cast<uint64_t>(phStream), Flags, 0);
    if (g_cfg.isolateNullAndDefaultStreams && Flags == 0u) {
        Flags = kCuStreamNonBlocking;
        const uint64_t n = g_statStreamsUpgraded.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8u) {
            LogLine("[FLEX-FIX] Upgraded cuStreamCreate Flags 0 -> CU_STREAM_NON_BLOCKING (#%llu)",
                    static_cast<unsigned long long>(n));
        }
    }
    return g_origCuStreamCreate(phStream, Flags);
}

int __fastcall Hook_cuStreamQuery(CUstream hStream) {
    FlightScope flight("cuStreamQuery", reinterpret_cast<uint64_t>(hStream), 0, 0);
    return g_origCuStreamQuery(ResolveEffectiveStream(hStream));
}

int __fastcall Hook_cuStreamSynchronize(CUstream hStream) {
    FlightScope flight("cuStreamSynchronize", reinterpret_cast<uint64_t>(hStream), 0, 0);
    const int res = g_origCuStreamSynchronize(ResolveEffectiveStream(hStream));
    NoteCudaResult("cuStreamSynchronize", res);
    return res;
}

int __fastcall Hook_cuStreamWaitEvent(CUstream hStream, CUevent hEvent, unsigned int Flags) {
    FlightScope flight("cuStreamWaitEvent", reinterpret_cast<uint64_t>(hStream), reinterpret_cast<uint64_t>(hEvent), Flags);
    const CUstream eff = ResolveEffectiveStream(hStream);
    ScopedHipSubmitLock hipLock;
    return g_origCuStreamWaitEvent(eff, hEvent, Flags);
}

int __fastcall Hook_cuEventRecord(CUevent hEvent, CUstream hStream) {
    FlightScope flight("cuEventRecord", reinterpret_cast<uint64_t>(hEvent), reinterpret_cast<uint64_t>(hStream), 0);
    const CUstream eff = ResolveEffectiveStream(hStream);
    ScopedHipSubmitLock hipLock;
    return g_origCuEventRecord(hEvent, eff);
}

int __fastcall Hook_cuMemHostAlloc(void** pp, size_t bytesize, unsigned int Flags) {
    FlightScope flight("cuMemHostAlloc", reinterpret_cast<uint64_t>(pp), bytesize, Flags);
    const int res = g_origCuMemHostAlloc(pp, bytesize, Flags);
    if (res == kCudaSuccess && pp != nullptr && *pp != nullptr) {
        RegisterPinnedRange(*pp, bytesize);
    }
    return res;
}

int __fastcall Hook_cuMemAllocHost_v2(void** pp, size_t bytesize) {
    FlightScope flight("cuMemAllocHost_v2", reinterpret_cast<uint64_t>(pp), bytesize, 0);
    int res = kCudaSuccess;
    CUcontext cur = nullptr;
    if (g_origCuMemHostAlloc != nullptr && g_origCuCtxGetCurrent != nullptr &&
        g_origCuCtxGetCurrent(&cur) == kCudaSuccess && cur != nullptr) {
        res = g_origCuMemHostAlloc(pp, bytesize, 0);
    } else {
        res = g_origCuMemAllocHost_v2(pp, bytesize);
    }
    if (res == kCudaSuccess && pp != nullptr && *pp != nullptr) {
        RegisterPinnedRange(*pp, bytesize);
    }
    return res;
}

int __fastcall Hook_cuMemAlloc_v2(CUdeviceptr* dptr, size_t bytesize) {
    FlightScope flight("cuMemAlloc_v2", reinterpret_cast<uint64_t>(dptr), bytesize, 0);
    const int res = g_origCuMemAlloc_v2(dptr, bytesize);
    NoteCudaResult("cuMemAlloc_v2", res);
    return res;
}

int __fastcall Hook_cuModuleLoadData(void** module, const void* image) {
    FlightScope flight("cuModuleLoadData", reinterpret_cast<uint64_t>(module), reinterpret_cast<uint64_t>(image), 0);
    AcquireSRWLockExclusive(&g_moduleLoadLock);
    const int res = g_origCuModuleLoadData(module, image);
    ReleaseSRWLockExclusive(&g_moduleLoadLock);
    NoteCudaResult("cuModuleLoadData", res);
    return res;
}

int __fastcall Hook_cuEventSynchronize(CUevent hEvent) {
    FlightScope flight("cuEventSynchronize", reinterpret_cast<uint64_t>(hEvent), 0, 0);
    const int res = g_origCuEventSynchronize(hEvent);
    NoteCudaResult("cuEventSynchronize", res);
    return res;
}

int __fastcall Hook_cuModuleLoadDataEx(void** module, const void* image, unsigned int numOptions, void* options, void** optionValues) {
    FlightScope flight("cuModuleLoadDataEx", reinterpret_cast<uint64_t>(module), reinterpret_cast<uint64_t>(image), numOptions);
    AcquireSRWLockExclusive(&g_moduleLoadLock);
    const int res = g_origCuModuleLoadDataEx(module, image, numOptions, options, optionValues);
    ReleaseSRWLockExclusive(&g_moduleLoadLock);
    NoteCudaResult("cuModuleLoadDataEx", res);
    return res;
}

int __fastcall Hook_cuModuleLoadFatBinary(void** module, const void* fatCubin) {
    FlightScope flight("cuModuleLoadFatBinary", reinterpret_cast<uint64_t>(module), reinterpret_cast<uint64_t>(fatCubin), 0);
    AcquireSRWLockExclusive(&g_moduleLoadLock);
    const int res = g_origCuModuleLoadFatBinary(module, fatCubin);
    ReleaseSRWLockExclusive(&g_moduleLoadLock);
    NoteCudaResult("cuModuleLoadFatBinary", res);
    return res;
}

int __fastcall Hook_cuMemFreeHost(void* p) {
    FlightScope flight("cuMemFreeHost", reinterpret_cast<uint64_t>(p), 0, 0);
    UnregisterPinnedRange(p);
    return g_origCuMemFreeHost(p);
}

int __fastcall Hook_cuMemFree_v2(CUdeviceptr dptr) {
    FlightScope flight("cuMemFree_v2", dptr, 0, 0);
    if (dptr != 0 && g_cfg.deferFlexGpuFree && IsFlexContextActive() &&
        g_origCuEventCreate != nullptr && g_origCuEventRecord != nullptr && g_origCuEventQuery != nullptr) {
        bool shouldSeal = false;
        size_t sealedCount = 0;
        AcquireSRWLockExclusive(&g_deferLock);
        g_openBatch.devPtrs.push_back(dptr);
        if (g_openBatch.texObjs.size() + g_openBatch.devPtrs.size() >= 16u) {
            shouldSeal = true;
        }
        sealedCount = g_sealedBatches.size();
        ReleaseSRWLockExclusive(&g_deferLock);
        if (shouldSeal) {
            SealOpenDeferredBatchIfNonEmpty();
        }
        if (sealedCount >= 4u) {
            DrainDeferredFlexFrees(false);
        }
        return kCudaSuccess;
    }
    const int res = g_origCuMemFree_v2(dptr);
    NoteCudaResult("cuMemFree_v2", res);
    return res;
}

int __fastcall Hook_cuMemcpyHtoDAsync_v2(CUdeviceptr dstDevice, const void* srcHost, size_t ByteCount, CUstream hStream) {
    FlightScope flight("cuMemcpyHtoDAsync_v2", dstDevice, ByteCount, reinterpret_cast<uint64_t>(hStream));
    const CUstream eff = ResolveEffectiveStream(hStream);
    int res = kCudaSuccess;
    if (g_cfg.stageUnpinnedHtoDAsync && IsFlexContextActive() && srcHost != nullptr && ByteCount > 0 && !IsPinnedHostRange(srcHost, ByteCount)) {
        res = StageHtoDAsyncChunked(dstDevice, srcHost, ByteCount, eff);
    } else {
        ScopedHipSubmitLock hipLock;
        res = g_origCuMemcpyHtoDAsync_v2(dstDevice, srcHost, ByteCount, eff);
    }
    NoteCudaResult("cuMemcpyHtoDAsync_v2", res);
    return res;
}

int __fastcall Hook_cuMemcpyDtoHAsync_v2(void* dstHost, CUdeviceptr srcDevice, size_t ByteCount, CUstream hStream) {
    FlightScope flight("cuMemcpyDtoHAsync_v2", reinterpret_cast<uint64_t>(dstHost), srcDevice, ByteCount);
    const CUstream eff = ResolveEffectiveStream(hStream);
    ScopedHipSubmitLock hipLock;
    const int res = g_origCuMemcpyDtoHAsync_v2(dstHost, srcDevice, ByteCount, eff);
    NoteCudaResult("cuMemcpyDtoHAsync_v2", res);
    return res;
}

int __fastcall Hook_cuMemcpyDtoDAsync_v2(CUdeviceptr dstDevice, CUdeviceptr srcDevice, size_t ByteCount, CUstream hStream) {
    FlightScope flight("cuMemcpyDtoDAsync_v2", dstDevice, srcDevice, ByteCount);
    const CUstream eff = ResolveEffectiveStream(hStream);
    ScopedHipSubmitLock hipLock;
    const int res = g_origCuMemcpyDtoDAsync_v2(dstDevice, srcDevice, ByteCount, eff);
    NoteCudaResult("cuMemcpyDtoDAsync_v2", res);
    return res;
}

int __fastcall Hook_cuMemcpyAsync(CUdeviceptr dst, CUdeviceptr src, size_t ByteCount, CUstream hStream) {
    FlightScope flight("cuMemcpyAsync", dst, src, ByteCount);
    const CUstream eff = ResolveEffectiveStream(hStream);
    ScopedHipSubmitLock hipLock;
    return g_origCuMemcpyAsync(dst, src, ByteCount, eff);
}

void SyncFlexStreamIfIsolated() {
    if (g_cfg.isolateNullAndDefaultStreams && IsFlexContextActive()) {
        if (CUstream fs = g_flexStream.load(std::memory_order_acquire)) {
            if (g_origCuStreamSynchronize != nullptr) {
                g_origCuStreamSynchronize(fs);
            }
        }
    }
}

int __fastcall Hook_cuMemcpyHtoD_v2(CUdeviceptr dstDevice, const void* srcHost, size_t ByteCount) {
    FlightScope flight("cuMemcpyHtoD_v2", dstDevice, ByteCount, reinterpret_cast<uint64_t>(srcHost));
    if (g_cfg.isolateNullAndDefaultStreams && IsFlexContextActive()) {
        if (CUstream fs = EnsureFlexStream()) {
            if (g_cfg.stageUnpinnedHtoDAsync && ByteCount > 0 && ByteCount <= kStagingSegmentBytes &&
                srcHost != nullptr && !IsPinnedHostRange(srcHost, ByteCount) && EnsureStagingReady()) {
                const int res = StageHtoDAsyncChunked(dstDevice, srcHost, ByteCount, fs);
                if (res != kCudaSuccess) {
                    return res;
                }
                return (g_origCuStreamSynchronize != nullptr) ? g_origCuStreamSynchronize(fs) : kCudaSuccess;
            }
            if (g_origCuStreamSynchronize != nullptr) {
                g_origCuStreamSynchronize(fs);
            }
        }
    }
    return g_origCuMemcpyHtoD_v2(dstDevice, srcHost, ByteCount);
}

int __fastcall Hook_cuMemcpyDtoH_v2(void* dstHost, CUdeviceptr srcDevice, size_t ByteCount) {
    FlightScope flight("cuMemcpyDtoH_v2", reinterpret_cast<uint64_t>(dstHost), srcDevice, ByteCount);
    SyncFlexStreamIfIsolated();
    return g_origCuMemcpyDtoH_v2(dstHost, srcDevice, ByteCount);
}

int __fastcall Hook_cuMemcpyDtoD_v2(CUdeviceptr dstDevice, CUdeviceptr srcDevice, size_t ByteCount) {
    FlightScope flight("cuMemcpyDtoD_v2", dstDevice, srcDevice, ByteCount);
    SyncFlexStreamIfIsolated();
    return g_origCuMemcpyDtoD_v2(dstDevice, srcDevice, ByteCount);
}

int __fastcall Hook_cuMemcpy(CUdeviceptr dst, CUdeviceptr src, size_t ByteCount) {
    FlightScope flight("cuMemcpy", dst, src, ByteCount);
    SyncFlexStreamIfIsolated();
    return g_origCuMemcpy(dst, src, ByteCount);
}

int __fastcall Hook_cuMemcpy3D_v2(const void* pCopy) {
    FlightScope flight("cuMemcpy3D_v2", reinterpret_cast<uint64_t>(pCopy), 0, 0);
    SyncFlexStreamIfIsolated();
    return g_origCuMemcpy3D_v2(pCopy);
}

int __fastcall Hook_cuMemsetD8Async(CUdeviceptr dstDevice, unsigned char uc, size_t N, CUstream hStream) {
    FlightScope flight("cuMemsetD8Async", dstDevice, N, reinterpret_cast<uint64_t>(hStream));
    const CUstream eff = ResolveEffectiveStream(hStream);
    ScopedHipSubmitLock hipLock;
    return g_origCuMemsetD8Async(dstDevice, uc, N, eff);
}

int __fastcall Hook_cuMemsetD16Async(CUdeviceptr dstDevice, unsigned short us, size_t N, CUstream hStream) {
    FlightScope flight("cuMemsetD16Async", dstDevice, N, reinterpret_cast<uint64_t>(hStream));
    const CUstream eff = ResolveEffectiveStream(hStream);
    ScopedHipSubmitLock hipLock;
    return g_origCuMemsetD16Async(dstDevice, us, N, eff);
}

int __fastcall Hook_cuMemsetD32Async(CUdeviceptr dstDevice, unsigned int ui, size_t N, CUstream hStream) {
    FlightScope flight("cuMemsetD32Async", dstDevice, N, reinterpret_cast<uint64_t>(hStream));
    const CUstream eff = ResolveEffectiveStream(hStream);
    ScopedHipSubmitLock hipLock;
    return g_origCuMemsetD32Async(dstDevice, ui, N, eff);
}

int __fastcall Hook_cuMemsetD8_v2(CUdeviceptr dstDevice, unsigned char uc, size_t N) {
    FlightScope flight("cuMemsetD8_v2", dstDevice, N, uc);
    SyncFlexStreamIfIsolated();
    return g_origCuMemsetD8_v2(dstDevice, uc, N);
}

int __fastcall Hook_cuMemsetD16_v2(CUdeviceptr dstDevice, unsigned short us, size_t N) {
    FlightScope flight("cuMemsetD16_v2", dstDevice, N, us);
    SyncFlexStreamIfIsolated();
    return g_origCuMemsetD16_v2(dstDevice, us, N);
}

int __fastcall Hook_cuMemsetD32_v2(CUdeviceptr dstDevice, unsigned int ui, size_t N) {
    FlightScope flight("cuMemsetD32_v2", dstDevice, N, ui);
    SyncFlexStreamIfIsolated();
    return g_origCuMemsetD32_v2(dstDevice, ui, N);
}

int __fastcall Hook_cuTexObjectCreate(CUtexObject* pTexObject, const void* pResDesc, const void* pTexDesc, const void* pResViewDesc) {
    FlightScope flight("cuTexObjectCreate", reinterpret_cast<uint64_t>(pTexObject), reinterpret_cast<uint64_t>(pResDesc), 0);
    const int res = g_origCuTexObjectCreate(pTexObject, pResDesc, pTexDesc, pResViewDesc);
    NoteCudaResult("cuTexObjectCreate", res);
    return res;
}

int __fastcall Hook_cuTexObjectDestroy(CUtexObject texObject) {
    FlightScope flight("cuTexObjectDestroy", texObject, 0, 0);
    if (texObject != 0 && g_cfg.deferFlexGpuFree && IsFlexContextActive() &&
        g_origCuEventCreate != nullptr && g_origCuEventRecord != nullptr && g_origCuEventQuery != nullptr) {
        bool shouldSeal = false;
        size_t sealedCount = 0;
        AcquireSRWLockExclusive(&g_deferLock);
        g_openBatch.texObjs.push_back(texObject);
        if (g_openBatch.texObjs.size() + g_openBatch.devPtrs.size() >= 16u) {
            shouldSeal = true;
        }
        sealedCount = g_sealedBatches.size();
        ReleaseSRWLockExclusive(&g_deferLock);
        if (shouldSeal) {
            SealOpenDeferredBatchIfNonEmpty();
        }
        if (sealedCount >= 4u) {
            DrainDeferredFlexFrees(false);
        }
        return kCudaSuccess;
    }
    const int res = g_origCuTexObjectDestroy(texObject);
    NoteCudaResult("cuTexObjectDestroy", res);
    return res;
}

int __fastcall Hook_cuLaunchKernel(void* f, unsigned int gridDimX, unsigned int gridDimY, unsigned int gridDimZ,
                                   unsigned int blockDimX, unsigned int blockDimY, unsigned int blockDimZ,
                                   unsigned int sharedMemBytes, CUstream hStream, void** kernelParams, void** extra) {
    FlightScope flight("cuLaunchKernel", reinterpret_cast<uint64_t>(f), gridDimX, reinterpret_cast<uint64_t>(hStream));
    const CUstream eff = ResolveEffectiveStream(hStream);
    if (g_cfg.deferFlexGpuFree && IsFlexContextActive()) {
        g_flexWorkSinceLastSeal.store(true, std::memory_order_release);
        SealOpenDeferredBatchIfNonEmpty();
    }
    ScopedHipSubmitLock hipLock;
    const int res = g_origCuLaunchKernel(f, gridDimX, gridDimY, gridDimZ, blockDimX, blockDimY, blockDimZ, sharedMemBytes, eff, kernelParams, extra);
    NoteCudaResult("cuLaunchKernel", res);
    return res;
}

int __fastcall Hook_flexInit(int version, void* errorCallback) {
    EnsureWatchdogStarted();
    FlightScope flight("flexInit", static_cast<uint64_t>(version), reinterpret_cast<uint64_t>(errorCallback), 0);
    const int res = g_origFlexInit(version, errorCallback);
    if (res == 0) {
        CaptureFlexContextIfUnset("flexInit");
    }
    return res;
}

void __fastcall Hook_flexUpdateSolver(void* solver, float dt, int numSubsteps, void* timers) {
    FlightScope flight("flexUpdateSolver", reinterpret_cast<uint64_t>(solver), static_cast<uint64_t>(numSubsteps), 0);
    CaptureFlexContextIfUnset("flexUpdateSolver");
    if (g_cfg.deferFlexGpuFree) {
        SealOpenDeferredBatchIfNonEmpty();
        DrainDeferredFlexFrees(false);
    }
    g_origFlexUpdateSolver(solver, dt, numSubsteps, timers);
}

uint64_t __fastcall Hook_flexSetConvexes(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                         uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
                                         uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12,
                                         uint64_t a13, uint64_t a14, uint64_t a15, uint64_t a16) {
    FlightScope flight("flexSetConvexes", a1, a12, a13);
    CaptureFlexContextIfUnset("flexSetConvexes");
    if (g_cfg.syncBeforeFlexCollisionUpdate && IsFlexContextActive() && g_origCuStreamSynchronize != nullptr) {
        g_origCuStreamSynchronize(ResolveEffectiveStream(nullptr));
    }
    const uint64_t ret = g_origFlexSetConvexes(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16);
    if (g_cfg.deferFlexGpuFree) {
        SealOpenDeferredBatchIfNonEmpty();
    }
    return ret;
}

uint64_t __fastcall Hook_flexSetTriangles(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                          uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
                                          uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12,
                                          uint64_t a13, uint64_t a14, uint64_t a15, uint64_t a16) {
    FlightScope flight("flexSetTriangles", a1, a5, 0);
    CaptureFlexContextIfUnset("flexSetTriangles");
    if (g_cfg.syncBeforeFlexCollisionUpdate && IsFlexContextActive() && g_origCuStreamSynchronize != nullptr) {
        g_origCuStreamSynchronize(ResolveEffectiveStream(nullptr));
    }
    const uint64_t ret = g_origFlexSetTriangles(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16);
    if (g_cfg.deferFlexGpuFree) {
        SealOpenDeferredBatchIfNonEmpty();
    }
    return ret;
}

uint64_t __fastcall Hook_flexDestroySolver(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                           uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
                                           uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12,
                                           uint64_t a13, uint64_t a14, uint64_t a15, uint64_t a16) {
    FlightScope flight("flexDestroySolver", a1, 0, 0);
    if (IsFlexContextActive() && g_origCuStreamSynchronize != nullptr) {
        g_origCuStreamSynchronize(ResolveEffectiveStream(nullptr));
    }
    if (g_cfg.deferFlexGpuFree) {
        DrainDeferredFlexFrees(true);
    }
    return g_origFlexDestroySolver(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16);
}

uint64_t __fastcall Hook_flexShutdown(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                      uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
                                      uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12,
                                      uint64_t a13, uint64_t a14, uint64_t a15, uint64_t a16) {
    FlightScope flight("flexShutdown", 0, 0, 0);
    if (IsFlexContextActive() && g_origCuStreamSynchronize != nullptr) {
        g_origCuStreamSynchronize(ResolveEffectiveStream(nullptr));
    }
    if (g_cfg.deferFlexGpuFree) {
        DrainDeferredFlexFrees(true);
    }
    return g_origFlexShutdown(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16);
}

bool HasAnyFlexCudaFixEnabled() {
    return g_cfg.isolateNullAndDefaultStreams || g_cfg.stageUnpinnedHtoDAsync ||
           g_cfg.deferFlexGpuFree || g_cfg.fixZludaCtxStackLeak ||
           g_cfg.serializeHipSubmissions || g_cfg.cudaFlightRecorder;
}

bool HookExport(HMODULE hMod, const char* modLabel, const char* expName, void* detour, void** origOut, bool logResult = false) {
    void* target = reinterpret_cast<void*>(GetProcAddress(hMod, expName));
    if (target == nullptr) {
        return false;
    }
    const MH_STATUS s1 = MH_CreateHook(target, detour, origOut);
    const MH_STATUS s2 = (s1 == MH_OK) ? MH_EnableHook(target) : s1;
    if (logResult || s2 != MH_OK) {
        LogLine("Hooked %s!%s at %p (MH status=%d).", modLabel, expName, target, static_cast<int>(s2));
    }
    return s2 == MH_OK;
}

void AttachNvcudaHooks(HMODULE hCuda) {
    const bool needFlexCudaFix = HasAnyFlexCudaFixEnabled();
    if (hCuda == nullptr || (!g_cfg.clampCudaComputeCapability && !needFlexCudaFix)) {
        return;
    }
    bool expected = false;
    if (!g_nvcudaHooked.compare_exchange_strong(expected, true)) {
        return;
    }

    if (g_cfg.clampCudaComputeCapability) {
        HookExport(hCuda, "nvcuda", "cuDeviceComputeCapability",
                   reinterpret_cast<void*>(&Hook_cuDeviceComputeCapability),
                   reinterpret_cast<void**>(&g_origCuDeviceComputeCapability), true);
        HookExport(hCuda, "nvcuda", "cuDeviceGetAttribute",
                   reinterpret_cast<void*>(&Hook_cuDeviceGetAttribute),
                   reinterpret_cast<void**>(&g_origCuDeviceGetAttribute), true);
    }

    if (!needFlexCudaFix) {
        return;
    }

    g_origCuCtxGetCurrent = reinterpret_cast<CuCtxGetCurrent_t>(GetProcAddress(hCuda, "cuCtxGetCurrent"));
    g_origCuEventCreate = reinterpret_cast<CuEventCreate_t>(GetProcAddress(hCuda, "cuEventCreate"));
    g_origCuEventDestroy_v2 = reinterpret_cast<CuEventDestroy_v2_t>(GetProcAddress(hCuda, "cuEventDestroy_v2"));
    if (g_origCuEventDestroy_v2 == nullptr) {
        g_origCuEventDestroy_v2 = reinterpret_cast<CuEventDestroy_v2_t>(GetProcAddress(hCuda, "cuEventDestroy"));
    }
    g_origCuEventQuery = reinterpret_cast<CuEventQuery_t>(GetProcAddress(hCuda, "cuEventQuery"));
    g_origCuStreamDestroy_v2 = reinterpret_cast<CuStreamDestroy_v2_t>(GetProcAddress(hCuda, "cuStreamDestroy_v2"));
    if (g_origCuStreamDestroy_v2 == nullptr) {
        g_origCuStreamDestroy_v2 = reinterpret_cast<CuStreamDestroy_v2_t>(GetProcAddress(hCuda, "cuStreamDestroy"));
    }

    int hookedCount = 0;
    auto regHook = [&](const char* name, void* detour, void** orig) {
        if (HookExport(hCuda, "nvcuda", name, detour, orig, false)) {
            ++hookedCount;
        }
    };

    regHook("cuCtxCreate_v2", reinterpret_cast<void*>(&Hook_cuCtxCreate_v2), reinterpret_cast<void**>(&g_origCuCtxCreate_v2));
    regHook("cuCtxDestroy_v2", reinterpret_cast<void*>(&Hook_cuCtxDestroy_v2), reinterpret_cast<void**>(&g_origCuCtxDestroy_v2));
    regHook("cuCtxDetach", reinterpret_cast<void*>(&Hook_cuCtxDetach), reinterpret_cast<void**>(&g_origCuCtxDetach));
    regHook("cuCtxSetCurrent", reinterpret_cast<void*>(&Hook_cuCtxSetCurrent), reinterpret_cast<void**>(&g_origCuCtxSetCurrent));
    regHook("cuCtxSynchronize", reinterpret_cast<void*>(&Hook_cuCtxSynchronize), reinterpret_cast<void**>(&g_origCuCtxSynchronize));

    regHook("cuStreamCreate", reinterpret_cast<void*>(&Hook_cuStreamCreate), reinterpret_cast<void**>(&g_origCuStreamCreate));
    regHook("cuStreamQuery", reinterpret_cast<void*>(&Hook_cuStreamQuery), reinterpret_cast<void**>(&g_origCuStreamQuery));
    regHook("cuStreamSynchronize", reinterpret_cast<void*>(&Hook_cuStreamSynchronize), reinterpret_cast<void**>(&g_origCuStreamSynchronize));
    regHook("cuStreamWaitEvent", reinterpret_cast<void*>(&Hook_cuStreamWaitEvent), reinterpret_cast<void**>(&g_origCuStreamWaitEvent));

    regHook("cuEventRecord", reinterpret_cast<void*>(&Hook_cuEventRecord), reinterpret_cast<void**>(&g_origCuEventRecord));
    regHook("cuEventSynchronize", reinterpret_cast<void*>(&Hook_cuEventSynchronize), reinterpret_cast<void**>(&g_origCuEventSynchronize));

    regHook("cuMemHostAlloc", reinterpret_cast<void*>(&Hook_cuMemHostAlloc), reinterpret_cast<void**>(&g_origCuMemHostAlloc));
    regHook("cuMemAllocHost_v2", reinterpret_cast<void*>(&Hook_cuMemAllocHost_v2), reinterpret_cast<void**>(&g_origCuMemAllocHost_v2));
    regHook("cuMemAlloc_v2", reinterpret_cast<void*>(&Hook_cuMemAlloc_v2), reinterpret_cast<void**>(&g_origCuMemAlloc_v2));
    regHook("cuMemFreeHost", reinterpret_cast<void*>(&Hook_cuMemFreeHost), reinterpret_cast<void**>(&g_origCuMemFreeHost));
    regHook("cuMemFree_v2", reinterpret_cast<void*>(&Hook_cuMemFree_v2), reinterpret_cast<void**>(&g_origCuMemFree_v2));
    regHook("cuModuleLoadData", reinterpret_cast<void*>(&Hook_cuModuleLoadData), reinterpret_cast<void**>(&g_origCuModuleLoadData));
    void* fnLoadData = reinterpret_cast<void*>(GetProcAddress(hCuda, "cuModuleLoadData"));
    if (fnLoadData == nullptr || reinterpret_cast<void*>(GetProcAddress(hCuda, "cuModuleLoadDataEx")) != fnLoadData) {
        regHook("cuModuleLoadDataEx", reinterpret_cast<void*>(&Hook_cuModuleLoadDataEx), reinterpret_cast<void**>(&g_origCuModuleLoadDataEx));
    }
    if (fnLoadData == nullptr || reinterpret_cast<void*>(GetProcAddress(hCuda, "cuModuleLoadFatBinary")) != fnLoadData) {
        regHook("cuModuleLoadFatBinary", reinterpret_cast<void*>(&Hook_cuModuleLoadFatBinary), reinterpret_cast<void**>(&g_origCuModuleLoadFatBinary));
    }

    regHook("cuMemcpyHtoDAsync_v2", reinterpret_cast<void*>(&Hook_cuMemcpyHtoDAsync_v2), reinterpret_cast<void**>(&g_origCuMemcpyHtoDAsync_v2));
    regHook("cuMemcpyDtoHAsync_v2", reinterpret_cast<void*>(&Hook_cuMemcpyDtoHAsync_v2), reinterpret_cast<void**>(&g_origCuMemcpyDtoHAsync_v2));
    regHook("cuMemcpyDtoDAsync_v2", reinterpret_cast<void*>(&Hook_cuMemcpyDtoDAsync_v2), reinterpret_cast<void**>(&g_origCuMemcpyDtoDAsync_v2));
    regHook("cuMemcpyAsync", reinterpret_cast<void*>(&Hook_cuMemcpyAsync), reinterpret_cast<void**>(&g_origCuMemcpyAsync));
    regHook("cuMemcpyHtoD_v2", reinterpret_cast<void*>(&Hook_cuMemcpyHtoD_v2), reinterpret_cast<void**>(&g_origCuMemcpyHtoD_v2));
    regHook("cuMemcpyDtoH_v2", reinterpret_cast<void*>(&Hook_cuMemcpyDtoH_v2), reinterpret_cast<void**>(&g_origCuMemcpyDtoH_v2));
    regHook("cuMemcpyDtoD_v2", reinterpret_cast<void*>(&Hook_cuMemcpyDtoD_v2), reinterpret_cast<void**>(&g_origCuMemcpyDtoD_v2));
    regHook("cuMemcpy", reinterpret_cast<void*>(&Hook_cuMemcpy), reinterpret_cast<void**>(&g_origCuMemcpy));
    regHook("cuMemcpy3D_v2", reinterpret_cast<void*>(&Hook_cuMemcpy3D_v2), reinterpret_cast<void**>(&g_origCuMemcpy3D_v2));

    regHook("cuMemsetD8Async", reinterpret_cast<void*>(&Hook_cuMemsetD8Async), reinterpret_cast<void**>(&g_origCuMemsetD8Async));
    regHook("cuMemsetD16Async", reinterpret_cast<void*>(&Hook_cuMemsetD16Async), reinterpret_cast<void**>(&g_origCuMemsetD16Async));
    regHook("cuMemsetD32Async", reinterpret_cast<void*>(&Hook_cuMemsetD32Async), reinterpret_cast<void**>(&g_origCuMemsetD32Async));
    regHook("cuMemsetD8_v2", reinterpret_cast<void*>(&Hook_cuMemsetD8_v2), reinterpret_cast<void**>(&g_origCuMemsetD8_v2));
    regHook("cuMemsetD16_v2", reinterpret_cast<void*>(&Hook_cuMemsetD16_v2), reinterpret_cast<void**>(&g_origCuMemsetD16_v2));
    regHook("cuMemsetD32_v2", reinterpret_cast<void*>(&Hook_cuMemsetD32_v2), reinterpret_cast<void**>(&g_origCuMemsetD32_v2));

    regHook("cuTexObjectCreate", reinterpret_cast<void*>(&Hook_cuTexObjectCreate), reinterpret_cast<void**>(&g_origCuTexObjectCreate));
    regHook("cuTexObjectDestroy", reinterpret_cast<void*>(&Hook_cuTexObjectDestroy), reinterpret_cast<void**>(&g_origCuTexObjectDestroy));
    regHook("cuLaunchKernel", reinterpret_cast<void*>(&Hook_cuLaunchKernel), reinterpret_cast<void**>(&g_origCuLaunchKernel));

    LogLine("[FLEX-FIX] Attached %d nvcuda.dll hooks (getCurrent=%p eventCreate=%p eventDestroy=%p).",
            hookedCount,
            reinterpret_cast<void*>(g_origCuCtxGetCurrent),
            reinterpret_cast<void*>(g_origCuEventCreate),
            reinterpret_cast<void*>(g_origCuEventDestroy_v2));
}

void AttachDebrisHooks(HMODULE hDebris) {
    if (hDebris == nullptr || !HasAnyFlexCudaFixEnabled()) {
        return;
    }
    bool expected = false;
    if (!g_debrisHooked.compare_exchange_strong(expected, true)) {
        return;
    }
    int hookedCount = 0;
    auto regHook = [&](const char* name, void* detour, void** orig) {
        if (HookExport(hDebris, "GFSDK_DebrisRelease_x64", name, detour, orig, false)) {
            ++hookedCount;
        }
    };
    regHook("flexInit", reinterpret_cast<void*>(&Hook_flexInit), reinterpret_cast<void**>(&g_origFlexInit));
    regHook("flexUpdateSolver", reinterpret_cast<void*>(&Hook_flexUpdateSolver), reinterpret_cast<void**>(&g_origFlexUpdateSolver));
    regHook("flexSetConvexes", reinterpret_cast<void*>(&Hook_flexSetConvexes), reinterpret_cast<void**>(&g_origFlexSetConvexes));
    regHook("flexSetTriangles", reinterpret_cast<void*>(&Hook_flexSetTriangles), reinterpret_cast<void**>(&g_origFlexSetTriangles));
    regHook("flexDestroySolver", reinterpret_cast<void*>(&Hook_flexDestroySolver), reinterpret_cast<void**>(&g_origFlexDestroySolver));
    regHook("flexShutdown", reinterpret_cast<void*>(&Hook_flexShutdown), reinterpret_cast<void**>(&g_origFlexShutdown));
    LogLine("[FLEX-FIX] Attached %d GFSDK_DebrisRelease_x64.dll FleX hooks.", hookedCount);
}

bool PatchBytesIfExact(uintptr_t addr, const uint8_t* expected, size_t len) {
    auto* ptr = reinterpret_cast<uint8_t*>(addr);
    if (std::memcmp(ptr, expected, len) != 0) {
        return false;
    }
    DWORD oldProt = 0;
    if (!VirtualProtect(ptr, len, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    std::memset(ptr, 0x90, len);
    DWORD dummy = 0;
    VirtualProtect(ptr, len, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), ptr, len);
    return true;
}

void AttachPhysX3GpuHooks(HMODULE hPxGpu) {
    if (hPxGpu == nullptr) {
        return;
    }
    bool expected = false;
    if (!g_physxGpuHooked.compare_exchange_strong(expected, true)) {
        return;
    }

    if (g_cfg.forceNoInterop) {
        if (void* fnDed = reinterpret_cast<void*>(GetProcAddress(hPxGpu, "usingDedicatedPhysXGpuDLL"))) {
            const MH_STATUS s1 = MH_CreateHook(fnDed, reinterpret_cast<void*>(&Hook_usingDedicatedPhysXGpuDLL), reinterpret_cast<void**>(&g_origUsingDedicatedPhysXGpuDLL));
            const MH_STATUS s2 = (s1 == MH_OK) ? MH_EnableHook(fnDed) : s1;
            LogLine("Hooked PhysX3Gpu_x64!usingDedicatedPhysXGpuDLL at %p -> 1 (MH status=%d).", fnDed, static_cast<int>(s2));
        }
    }

    if (g_cfg.clampCudaComputeCapability) {
        const auto base = reinterpret_cast<uintptr_t>(hPxGpu);
        constexpr uint8_t kExpectedMajorJmp[6] = {0x0F, 0x8F, 0xE0, 0x01, 0x00, 0x00};
        constexpr uint8_t kExpectedMinorJmp[6] = {0x0F, 0x8F, 0xD4, 0x01, 0x00, 0x00};
        const bool p1 = PatchBytesIfExact(base + kPhysX3GpuCcMajorJmpRva, kExpectedMajorJmp, sizeof(kExpectedMajorJmp));
        const bool p2 = PatchBytesIfExact(base + kPhysX3GpuCcMinorJmpRva, kExpectedMinorJmp, sizeof(kExpectedMinorJmp));
        LogLine("PhysX3Gpu_x64 CC<=5.2 NOP patch at +0x6DE3E (%s) & +0x6DE4A (%s).",
                p1 ? "OK" : "MISMATCH", p2 ? "OK" : "MISMATCH");
    }
}

// ---------------------------------------------------------------------------
// ntdll!LdrRegisterDllNotification for Clean Delay-Load Interception
// ---------------------------------------------------------------------------
struct LDR_UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};

struct LDR_DLL_LOADED_NOTIFICATION_DATA {
    ULONG Flags;
    const LDR_UNICODE_STRING* FullDllName;
    const LDR_UNICODE_STRING* BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
};

constexpr ULONG kLdrDllNotificationReasonLoaded = 1;
using PLDR_DLL_NOTIFICATION_FUNCTION = VOID (CALLBACK*)(ULONG NotificationReason, const LDR_DLL_LOADED_NOTIFICATION_DATA* NotificationData, PVOID Context);
using LdrRegisterDllNotification_t = LONG (NTAPI*)(ULONG Flags, PLDR_DLL_NOTIFICATION_FUNCTION NotificationFunction, PVOID Context, PVOID* Cookie);
using LdrUnregisterDllNotification_t = LONG (NTAPI*)(PVOID Cookie);

PVOID g_ldrCookie = nullptr;
LdrUnregisterDllNotification_t g_pfnLdrUnregisterDllNotification = nullptr;

bool UnicodeEqualsIgnoreCase(const LDR_UNICODE_STRING* ustr, const wchar_t* lit) {
    if (ustr == nullptr || ustr->Buffer == nullptr || lit == nullptr) {
        return false;
    }
    const size_t litLen = std::wcslen(lit);
    const size_t uLen = ustr->Length / sizeof(wchar_t);
    if (uLen != litLen) {
        return false;
    }
    for (size_t i = 0; i < uLen; ++i) {
        wchar_t ca = ustr->Buffer[i];
        wchar_t cb = lit[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca + (L'a' - L'A'));
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb + (L'a' - L'A'));
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

void AttachPhysX3Hooks(HMODULE hPx3) {
    if (hPx3 == nullptr) {
        return;
    }
    bool expected = false;
    if (!g_pxCreateBaseHooked.compare_exchange_strong(expected, true)) {
        return;
    }
    if (void* fnCreate = reinterpret_cast<void*>(GetProcAddress(hPx3, "PxCreateBasePhysics"))) {
        const MH_STATUS s1 = MH_CreateHook(fnCreate, reinterpret_cast<void*>(&Hook_PxCreateBasePhysics), reinterpret_cast<void**>(&g_origPxCreateBasePhysics));
        const MH_STATUS s2 = (s1 == MH_OK) ? MH_EnableHook(fnCreate) : s1;
        LogLine("Hooked PhysX3_x64!PxCreateBasePhysics at %p (MH status=%d).", fnCreate, static_cast<int>(s2));
    }
    if (auto fnGet = reinterpret_cast<PxGetPhysics_t>(GetProcAddress(hPx3, "PxGetPhysics"))) {
        if (void* existingPhysics = fnGet()) {
            InstallPxPhysicsVtableHook(existingPhysics);
        }
    }
}

void AttachApexFrameworkHooks(HMODULE hApex) {
    if (hApex == nullptr) {
        return;
    }
    bool expected = false;
    if (!g_apexCreateSdkHooked.compare_exchange_strong(expected, true)) {
        return;
    }
    if (void* fnCreateApex = reinterpret_cast<void*>(GetProcAddress(hApex, "NxCreateApexSDK"))) {
        const MH_STATUS s1 = MH_CreateHook(fnCreateApex, reinterpret_cast<void*>(&Hook_NxCreateApexSDK), reinterpret_cast<void**>(&g_origNxCreateApexSDK));
        const MH_STATUS s2 = (s1 == MH_OK) ? MH_EnableHook(fnCreateApex) : s1;
        LogLine("Hooked ApexFramework_x64!NxCreateApexSDK at %p (MH status=%d).", fnCreateApex, static_cast<int>(s2));
    }
    if (auto fnGetApex = reinterpret_cast<NxGetApexSDK_t>(GetProcAddress(hApex, "NxGetApexSDK"))) {
        if (void* existingSdk = fnGetApex()) {
            InstallNxApexSdkVtableHook(existingSdk);
        }
    }
}

VOID CALLBACK OnDllNotification(ULONG reason, const LDR_DLL_LOADED_NOTIFICATION_DATA* data, PVOID) {
    if (reason != kLdrDllNotificationReasonLoaded || data == nullptr || data->BaseDllName == nullptr) {
        return;
    }
    const HMODULE hMod = static_cast<HMODULE>(data->DllBase);
    {
        wchar_t loadedName[128]{};
        const size_t copyLen = std::min<size_t>(data->BaseDllName->Length / sizeof(wchar_t), 127);
        for (size_t i = 0; i < copyLen; ++i) {
            loadedName[i] = data->BaseDllName->Buffer[i];
        }
        if (IsInterestingModuleName(loadedName)) {
            LogLine("MODULE LOAD: %ls base=%p size=0x%lX",
                    loadedName,
                    data->DllBase,
                    static_cast<unsigned long>(data->SizeOfImage));
        }
    }
    if (UnicodeEqualsIgnoreCase(data->BaseDllName, L"nvcuda.dll")) {
        AttachNvcudaHooks(hMod);
    } else if (UnicodeEqualsIgnoreCase(data->BaseDllName, L"PhysX3Gpu_x64.dll")) {
        g_hModPhysX3Gpu.store(hMod, std::memory_order_release);
        AttachPhysX3GpuHooks(hMod);
    } else if (UnicodeEqualsIgnoreCase(data->BaseDllName, L"cudart64_55.dll")) {
        g_hModCudart55.store(hMod, std::memory_order_release);
    } else if (UnicodeEqualsIgnoreCase(data->BaseDllName, L"GFSDK_DebrisRelease_x64.dll")) {
        g_hModDebris.store(hMod, std::memory_order_release);
        AttachDebrisHooks(hMod);
    } else if (UnicodeEqualsIgnoreCase(data->BaseDllName, L"PhysX3_x64.dll")) {
        AttachPhysX3Hooks(hMod);
    } else if (UnicodeEqualsIgnoreCase(data->BaseDllName, L"APEX_Particles_x64.dll")) {
        InstallRenderDiagForParticles(hMod);
    } else if (UnicodeEqualsIgnoreCase(data->BaseDllName, L"APEX_TurbulenceFS_x64.dll")) {
        InstallRenderDiagForTurbulence(hMod);
    } else if (UnicodeEqualsIgnoreCase(data->BaseDllName, L"ApexFramework_x64.dll")) {
        InstallRenderDiagForApexFramework(hMod);
        AttachApexFrameworkHooks(hMod);
    }
}

void InitializePlugin() {
    GetDirFromModule(nullptr, g_exeDir, MAX_PATH);
    GetDirFromModule(g_hSelf, g_selfDir, MAX_PATH);
    LoadConfig();

    g_cpuDispatcher.configure(g_cfg.workerThreads);

    LogLine("=== ArkhamKnightPhysXUnlock session start ===");
    LogLine("ArkhamKnightPhysXUnlock initialized: WorkerThreads=%u ClampCC=%d ForceNoInterop=%d RouteApexToCpu=%d AllowPhysX3Gpu=%d AppendLog=%d ProfileApexTasks=%d HookApexRenderDiag=%d",
            g_cfg.workerThreads,
            g_cfg.clampCudaComputeCapability ? 1 : 0,
            g_cfg.forceNoInterop ? 1 : 0,
            g_cfg.routeZeroPtxApexToCpu ? 1 : 0,
            g_cfg.allowPhysX3GpuDispatcher ? 1 : 0,
            g_cfg.appendLog ? 1 : 0,
            g_cfg.profileApexTasks ? 1 : 0,
            g_cfg.hookApexRenderDiag ? 1 : 0);
    LogLine("FleX/CUDA config: IsolateStreams=%d StageUnpinnedHtoD=%d DeferFlexFree=%d FixZludaCtxStack=%d SyncBeforeCollision=%d SerializeHip=%d CudaFlightRecorder=%d",
            g_cfg.isolateNullAndDefaultStreams ? 1 : 0,
            g_cfg.stageUnpinnedHtoDAsync ? 1 : 0,
            g_cfg.deferFlexGpuFree ? 1 : 0,
            g_cfg.fixZludaCtxStackLeak ? 1 : 0,
            g_cfg.syncBeforeFlexCollisionUpdate ? 1 : 0,
            g_cfg.serializeHipSubmissions ? 1 : 0,
            g_cfg.cudaFlightRecorder ? 1 : 0);
    InitTaskProfiler(g_cpuDispatcher.getWorkerCount());

    const MH_STATUS mhInit = MH_Initialize();
    if (mhInit != MH_OK && mhInit != MH_ERROR_ALREADY_INITIALIZED) {
        LogLine("MH_Initialize failed: %d", static_cast<int>(mhInit));
        return;
    }

    if (HMODULE hPx3 = GetModuleHandleW(L"PhysX3_x64.dll")) {
        AttachPhysX3Hooks(hPx3);
    }
    if (HMODULE hApex = GetModuleHandleW(L"ApexFramework_x64.dll")) {
        AttachApexFrameworkHooks(hApex);
    }

    if (HMODULE hCuda = GetModuleHandleW(L"nvcuda.dll")) {
        AttachNvcudaHooks(hCuda);
    }
    if (HMODULE hPxGpu = GetModuleHandleW(L"PhysX3Gpu_x64.dll")) {
        g_hModPhysX3Gpu.store(hPxGpu, std::memory_order_release);
        AttachPhysX3GpuHooks(hPxGpu);
    }
    if (HMODULE hCudart = GetModuleHandleW(L"cudart64_55.dll")) {
        g_hModCudart55.store(hCudart, std::memory_order_release);
    }
    if (HMODULE hDebris = GetModuleHandleW(L"GFSDK_DebrisRelease_x64.dll")) {
        g_hModDebris.store(hDebris, std::memory_order_release);
        AttachDebrisHooks(hDebris);
    }

    if (HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll")) {
        auto fnReg = reinterpret_cast<LdrRegisterDllNotification_t>(GetProcAddress(hNtdll, "LdrRegisterDllNotification"));
        g_pfnLdrUnregisterDllNotification = reinterpret_cast<LdrUnregisterDllNotification_t>(GetProcAddress(hNtdll, "LdrUnregisterDllNotification"));
        if (fnReg != nullptr) {
            const LONG nt = fnReg(0, &OnDllNotification, nullptr, &g_ldrCookie);
            LogLine("LdrRegisterDllNotification status=0x%08lX cookie=%p.", static_cast<unsigned long>(nt), g_ldrCookie);
        }
    }
    TryInstallRenderDiagLoadedModules();
}

void ShutdownPlugin(bool processTerminating) {
    if (g_ldrCookie != nullptr && g_pfnLdrUnregisterDllNotification != nullptr) {
        g_pfnLdrUnregisterDllNotification(g_ldrCookie);
        g_ldrCookie = nullptr;
    }
    StopWatchdog(processTerminating);
    if (HasAnyFlexCudaFixEnabled()) {
        LogFlexFixSummary("[FLEX-FIX SUMMARY]");
    }
    g_cpuDispatcher.shutdown(processTerminating);
    if (g_cfg.profileApexTasks && !processTerminating) {
        LogCumulativeProfile();
    }
    if (g_cfg.hookApexRenderDiag && !processTerminating) {
        LogRenderDiagSummary();
    }
    if (!processTerminating) {
        MH_DisableHook(MH_ALL_HOOKS);
        MH_Uninitialize();
    }
    FlushLog();
    CloseLog();
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        g_hSelf = hModule;
        DisableThreadLibraryCalls(hModule);
        InitializePlugin();
    } else if (ul_reason_for_call == DLL_PROCESS_DETACH) {
        ShutdownPlugin(lpReserved != nullptr);
    }
    return TRUE;
}
