#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

constexpr int32_t kNvapiOk = 0;
constexpr int32_t kNvapiInvalidArgument = -5;
constexpr uint32_t kSpoofedDriverVersion = 56094u; // 560.94 (>= 196.21 / 0x4CA5)

SRWLOCK g_logLock = SRWLOCK_INIT;
bool g_startupLogged = false;
constexpr size_t kMaxLoggedIds = 128;
uint32_t g_loggedIds[kMaxLoggedIds] = {};
size_t g_loggedIdCount = 0;

bool IsDedicatedMode() {
    char buf[16] = {};
    DWORD len = GetEnvironmentVariableA("NVAPI_SHIM_DEDICATED", buf, static_cast<DWORD>(sizeof(buf)));
    if (len == 1 && buf[0] == '0') {
        return false;
    }
    return true;
}

bool ShouldLogAllQueries() {
    char buf[16] = {};
    DWORD len = GetEnvironmentVariableA("NVAPI_SHIM_LOG_QUERIES", buf, static_cast<DWORD>(sizeof(buf)));
    return (len == 1 && buf[0] == '1');
}

void SafeCopyStr(char* dst, size_t dstSize, const char* src) {
    if (!dst || dstSize == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    for (; i + 1 < dstSize && src[i] != '\0'; ++i) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

void AppendLogLine(const char* line) {
    wchar_t exePath[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return;
    }
    wchar_t* lastSlash = nullptr;
    for (DWORD i = 0; i < len; ++i) {
        if (exePath[i] == L'\\' || exePath[i] == L'/') {
            lastSlash = &exePath[i];
        }
    }
    if (!lastSlash) {
        return;
    }
    constexpr wchar_t kLogName[] = L"nvapi_shim.log";
    size_t dirLen = static_cast<size_t>(lastSlash - exePath + 1);
    if (dirLen + (sizeof(kLogName) / sizeof(wchar_t)) > MAX_PATH) {
        return;
    }
    std::memcpy(lastSlash + 1, kLogName, sizeof(kLogName));

    static bool s_logTruncated = false;
    const bool firstWrite = !s_logTruncated;
    s_logTruncated = true;

    HANDLE hFile = CreateFileW(
        exePath,
        firstWrite ? GENERIC_WRITE : FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        firstWrite ? CREATE_ALWAYS : OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );
    if (hFile == INVALID_HANDLE_VALUE) {
        return;
    }
    if (!firstWrite) {
        SetFilePointer(hFile, 0, nullptr, FILE_END);
    }
    DWORD written = 0;
    WriteFile(hFile, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
    CloseHandle(hFile);
}

void LogStartupBannerLocked() {
    if (g_startupLogged) {
        return;
    }
    g_startupLogged = true;

    SYSTEMTIME st = {};
    GetLocalTime(&st);

    char modPath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, modPath, MAX_PATH);
    for (size_t i = 0; modPath[i] != '\0'; ++i) {
        auto toLower = [](char c) -> char {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        };
        if (i > 0 && modPath[i] == ':' && modPath[i + 1] == '\\' &&
            toLower(modPath[i + 2]) == 'u' && toLower(modPath[i + 3]) == 's' &&
            toLower(modPath[i + 4]) == 'e' && toLower(modPath[i + 5]) == 'r' &&
            toLower(modPath[i + 6]) == 's' && modPath[i + 7] == '\\') {
            const size_t segStart = i + 8;
            size_t segEnd = segStart;
            while (modPath[segEnd] != '\0' && modPath[segEnd] != '\\' && modPath[segEnd] != '/') {
                ++segEnd;
            }
            if (segEnd > segStart) {
                const char kUser[] = "<USER>";
                const size_t kUserLen = 6;
                const size_t tailLen = std::strlen(modPath + segEnd);
                if (segStart + kUserLen + tailLen < sizeof(modPath)) {
                    std::memmove(modPath + segStart + kUserLen, modPath + segEnd, tailLen + 1);
                    std::memcpy(modPath + segStart, kUser, kUserLen);
                }
            }
            break;
        }
    }

    const char* arch = (sizeof(void*) == 8) ? "x64" : "x86";
    const int dedicated = IsDedicatedMode() ? 1 : 0;

    char buf[768] = {};
    std::snprintf(
        buf,
        sizeof(buf),
        "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [nvapi_shim %s] Loaded in \"%s\" | dedicated=%d | drv=%u\r\n",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        arch,
        modPath,
        dedicated,
        kSpoofedDriverVersion
    );
    AppendLogLine(buf);
}

void LogIdOnce(uint32_t id, const char* name, bool handled) {
    if (!handled && !ShouldLogAllQueries()) {
        return;
    }
    AcquireSRWLockExclusive(&g_logLock);
    for (size_t i = 0; i < g_loggedIdCount; ++i) {
        if (g_loggedIds[i] == id) {
            ReleaseSRWLockExclusive(&g_logLock);
            return;
        }
    }
    if (g_loggedIdCount < kMaxLoggedIds) {
        g_loggedIds[g_loggedIdCount++] = id;
    }
    LogStartupBannerLocked();
    char buf[256] = {};
    std::snprintf(
        buf,
        sizeof(buf),
        "  [%s] 0x%08X (%s)\r\n",
        handled ? "HANDLED" : "NULL",
        id,
        name ? name : "unimplemented"
    );
    AppendLogLine(buf);
    ReleaseSRWLockExclusive(&g_logLock);
}

// ---------------------------------------------------------------------------
// NVAPI Struct Definitions (verified against PhysXDevice64.dll / PhysXDevice.dll)
// ---------------------------------------------------------------------------

#pragma pack(push, 8)
struct NvDisplayDriverVersion {
    uint32_t version;
    uint32_t drvVersion;
    uint32_t bldChangeListNum;
    char szBuildBranchString[64];
    char szAdapterString[64];
};
#pragma pack(pop)
static_assert(sizeof(NvDisplayDriverVersion) == 140, "NvDisplayDriverVersion must be 140 bytes (0x8C)");

struct NvGpuCudaEntry {
    void* hPhysicalGpu;
    uint32_t flags;
};

struct NvGpuCudaEnumComputeCapableGpus {
    uint32_t version;
    uint32_t gpuCount;
    NvGpuCudaEntry gpus[8];
};

#if defined(_WIN64)
static_assert(sizeof(NvGpuCudaEnumComputeCapableGpus) == 136, "x64 NV_GPU_CUDA_ENUM must be 136 bytes (0x88)");
#else
static_assert(sizeof(NvGpuCudaEnumComputeCapableGpus) == 72, "x86 NV_GPU_CUDA_ENUM must be 72 bytes (0x48)");
#endif

// ---------------------------------------------------------------------------
// Implemented PhysX/CUDA-safe NVAPI Endpoints (__cdecl on x86, Win64 on x64)
// ---------------------------------------------------------------------------

int32_t __cdecl Shim_NvAPI_Initialize() {
    AcquireSRWLockExclusive(&g_logLock);
    LogStartupBannerLocked();
    ReleaseSRWLockExclusive(&g_logLock);
    LogIdOnce(0x0150E828u, "NvAPI_Initialize", true);
    return kNvapiOk;
}

int32_t __cdecl Shim_NvAPI_Unload() {
    LogIdOnce(0xD22BDD7Eu, "NvAPI_Unload", true);
    return kNvapiOk;
}

int32_t __cdecl Shim_NvAPI_SYS_GetDriverAndBranchVersion(uint32_t* pDriverVersion, char* szBuildBranchString) {
    LogIdOnce(0x01053FA5u, "NvAPI_SYS_GetDriverAndBranchVersion", true);
    if (!pDriverVersion) {
        return kNvapiInvalidArgument;
    }
    *pDriverVersion = kSpoofedDriverVersion;
    if (szBuildBranchString) {
        SafeCopyStr(szBuildBranchString, 64, "r560_00");
    }
    return kNvapiOk;
}

int32_t __cdecl Shim_NvAPI_GetDisplayDriverVersion(void* /*hNvDisplay*/, NvDisplayDriverVersion* pVersion) {
    LogIdOnce(0xF951A4D1u, "NvAPI_GetDisplayDriverVersion", true);
    if (!pVersion) {
        return kNvapiInvalidArgument;
    }
    pVersion->drvVersion = kSpoofedDriverVersion;
    pVersion->bldChangeListNum = 0;
    SafeCopyStr(pVersion->szBuildBranchString, sizeof(pVersion->szBuildBranchString), "r560_00");
    SafeCopyStr(pVersion->szAdapterString, sizeof(pVersion->szAdapterString), "AMD Radeon GPU (PhysX Bridge)");
    return kNvapiOk;
}

int32_t __cdecl Shim_NvAPI_GPU_CudaEnumComputeCapableGpus(NvGpuCudaEnumComputeCapableGpus* pGpus) {
    LogIdOnce(0x5786CC6Eu, "NvAPI_GPU_CudaEnumComputeCapableGpus", true);
    if (!pGpus) {
        return kNvapiInvalidArgument;
    }
    pGpus->gpuCount = 1;
    std::memset(pGpus->gpus, 0, sizeof(pGpus->gpus));
    pGpus->gpus[0].hPhysicalGpu = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1001u));
    pGpus->gpus[0].flags = 0x03u; // Bit 1 (0x02) = PhysX-capable/enabled GPU
    return kNvapiOk;
}

int32_t __cdecl Shim_NvAPI_GetGPUIDfromPhysicalGPU(void* /*hPhysicalGpu*/, uint32_t* pGpuId) {
    LogIdOnce(0x6533EA3Eu, "NvAPI_GetGPUIDfromPhysicalGPU", true);
    if (!pGpuId) {
        return kNvapiInvalidArgument;
    }
    *pGpuId = 0x0100u; // Must be non-zero for physxDevGetCudaOrdinal()
    return kNvapiOk;
}

int32_t __cdecl Shim_NvAPI_GetPhysicalGPUFromGPUID(uint32_t /*gpuId*/, void** pPhysicalGpu) {
    LogIdOnce(0x5380AD1Au, "NvAPI_GetPhysicalGPUFromGPUID", true);
    if (!pPhysicalGpu) {
        return kNvapiInvalidArgument;
    }
    *pPhysicalGpu = nullptr; // Full pointer-width write (8B on x64, 4B on x86)
    return kNvapiOk;
}

int32_t __cdecl Shim_NvAPI_GetAssociatedNvidiaDisplayHandle(const char* /*szDisplayName*/, void** pNvDispHandle) {
    LogIdOnce(0x35C29134u, "NvAPI_GetAssociatedNvidiaDisplayHandle", true);
    if (!pNvDispHandle) {
        return kNvapiInvalidArgument;
    }
    *pNvDispHandle = reinterpret_cast<void*>(static_cast<uintptr_t>(0x2001u));
    return kNvapiOk;
}

int32_t __cdecl Shim_NvAPI_GetPhysicalGPUsFromDisplay(void* /*hNvDisp*/, void* nvGPUHandle[64], uint32_t* pGpuCount) {
    LogIdOnce(0x34EF9506u, "NvAPI_GetPhysicalGPUsFromDisplay", true);
    if (!nvGPUHandle || !pGpuCount) {
        return kNvapiInvalidArgument;
    }
    *pGpuCount = 1;
    // 0x2002 (!= 0x1001) makes physxDevUsingDedicatedGPU() return true -> NO_INTEROP (mInteropMode = 0)
    const uintptr_t handleVal = IsDedicatedMode() ? 0x2002u : 0x1001u;
    nvGPUHandle[0] = reinterpret_cast<void*>(handleVal);
    return kNvapiOk;
}

int32_t __cdecl Shim_NvAPI_GetErrorMessage(int32_t /*nr*/, char szDesc[64]) {
    LogIdOnce(0x6C2D048Cu, "NvAPI_GetErrorMessage", true);
    if (szDesc) {
        SafeCopyStr(szDesc, 64, "NVAPI_OK");
    }
    return kNvapiOk;
}

} // namespace

extern "C" void* __cdecl nvapi_QueryInterface(uint32_t id) {
    switch (id) {
        case 0x0150E828u: return reinterpret_cast<void*>(&Shim_NvAPI_Initialize);
        case 0xD22BDD7Eu: return reinterpret_cast<void*>(&Shim_NvAPI_Unload);
        case 0x01053FA5u: return reinterpret_cast<void*>(&Shim_NvAPI_SYS_GetDriverAndBranchVersion);
        case 0xF951A4D1u: return reinterpret_cast<void*>(&Shim_NvAPI_GetDisplayDriverVersion);
        case 0x5786CC6Eu: return reinterpret_cast<void*>(&Shim_NvAPI_GPU_CudaEnumComputeCapableGpus);
        case 0x6533EA3Eu: return reinterpret_cast<void*>(&Shim_NvAPI_GetGPUIDfromPhysicalGPU);
        case 0x5380AD1Au: return reinterpret_cast<void*>(&Shim_NvAPI_GetPhysicalGPUFromGPUID);
        case 0x35C29134u: return reinterpret_cast<void*>(&Shim_NvAPI_GetAssociatedNvidiaDisplayHandle);
        case 0x34EF9506u: return reinterpret_cast<void*>(&Shim_NvAPI_GetPhysicalGPUsFromDisplay);
        case 0x6C2D048Cu: return reinterpret_cast<void*>(&Shim_NvAPI_GetErrorMessage);
        default:
            LogIdOnce(id, nullptr, false);
            return nullptr;
    }
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID /*lpReserved*/) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}
