# Batman: Arkham Knight — AMD GameWorks PhysX Unlock: Technical Reference

This document details the architecture, root-cause forensics, C++ implementation, configuration matrix, build system, and extension paths for **Batman: Arkham Knight — AMD GameWorks PhysX Unlock**.

---

## 1. Architecture & Runtime Dataflow

```text
BatmanAK.exe (UE3 x64, 1.6.2.0)
 ├── dinput8.dll (Ultimate ASI Loader x64)
 │    └── plugins\ArkhamKnightPhysXUnlock.asi
 │         ├── LdrRegisterDllNotification + MinHook
 │         ├── WorkStealingCpuDispatcher (CPU PhysX tasks)
 │         ├── PhysX3Gpu_x64 CC clamp (<= 5.2) + ForceNoInterop
 │         ├── nvcuda.dll hooks (35 Driver API exports)
 │         ├── GFSDK_DebrisRelease_x64.dll hooks (6 FleX exports)
 │         └── 16 MB pinned host staging ring + 2048-entry flight recorder
 │
 ├── nvapi64.dll (src/nvapi_shim/nvapi_shim.cpp)
 │    ├── Answers strictly 10 PhysX / CUDA nvapi_QueryInterface IDs
 │    └── Returns nullptr for all D3D11 / SLI / Stereo / Mosaic queries
 │         └── UE3 D3D11 rendering stays 100% native on AMD (amdxx64.dll)
 │
 ├── PhysXUpdateLoader64.dll
 │    └── 64-bit Registry GUID {351C9090-206D-4915-AF80-86C5F4F22ECD}
 │         (NVIDIA PhysX System Software 9.23.1019)
 │         ├── APEX_Particles_x64.dll 1.3.1.5 (20 fatbins / 72 kernels, PTX 4.1 sm_50)
 │         ├── APEX_TurbulenceFS_x64.dll 1.3.1.5 (13 fatbins / 105 kernels, PTX 4.1 sm_50)
 │         └── ImplicitLibs\PhysX3Gpu_x64.dll 3.3.1.4 (5 fatbins / 51 kernels, PTX 4.1 sm_50)
 │
 ├── GFSDK_DebrisRelease_x64.dll 1.0.0.2 (NVIDIA FleX Paper/Debris)
 │    ├── 2 fatbins / 49 PTX v3.2 kernels (flex.cu: 45, sort.cu: 4 CUB 1.0.2)
 │    └── cudart64_55.dll (6.14.11.5050)
 │
 ├── nvcuda.dll (Stock ZLUDA v7-preview.28)
 │    └── Translates CUDA Driver API & PTX -> AMD HIP (amdhip64_7.dll + amd_comgr_3.dll)
 │         └── Executes on AMD RDNA GPUs
 │
 └── Native D3D11 GameWorks (No CUDA required)
      ├── GFSDK_PSM.win64.dll (Enhanced Rain) -> amdxx64.dll
      └── GFSDK_GodraysLib.x64.dll (Enhanced Light Shafts) -> amdxx64.dll
```

---

## 2. Root Causes Solved (The 4 Technical Blockers on AMD)

### 2.1 NVAPI Detection Gate vs. D3D11 Corruption
*Batman: Arkham Knight* queries `nvapi64.dll!nvapi_QueryInterface` during startup to determine whether NVIDIA PhysX hardware acceleration and CUDA are available. Spoofing a full NVAPI implementation causes Unreal Engine 3 to take NVIDIA-specific Direct3D 11 paths (SLI, stereo, vendor-specific D3D11 extensions), which corrupts or crashes rendering on AMD's `amdxx64.dll` driver.

**Solution:** `src/nvapi_shim/nvapi_shim.cpp` implements a minimal `nvapi64.dll` bridge that answers **strictly** the 10 PhysX/CUDA `nvapi_QueryInterface` IDs and returns `nullptr` for every other query, keeping D3D11 100% native on AMD.

### 2.2 Missing Interactive Smoke/Fog (`0 PTX` in Bundled APEX `1.3.1.3`)
The game's bundled `APEX_TurbulenceFS_x64.dll` (`1.3.1.3`) and `APEX_Particles_x64.dll` (`1.3.1.3`) contain only compiled Kepler SASS with **0 PTX** embedded, so ZLUDA has no intermediate representation to compile to AMDGCN. Furthermore, `TurbulenceFSSceneCPU` (`0x994A0`) lacks `TurbulenceFSActor::prepareRenderResources` (`0x6C2A0`, which is GPU-only at `0x9BAEE`), meaning CPU fallback cannot render Interactive Smoke/Fog.

**Solution:** Installing the official **NVIDIA PhysX System Software `9.23.1019`** registers 64-bit GUID `{351C9090-206D-4915-AF80-86C5F4F22ECD}`, causing `PhysXUpdateLoader64.dll` to load `APEX_Particles_x64.dll` `1.3.1.5`, `APEX_TurbulenceFS_x64.dll` `1.3.1.5`, and `ImplicitLibs\PhysX3Gpu_x64.dll` `3.3.1.4`. All 38 fatbins in these system DLLs contain PTX 4.1 (`sm_50`), which ZLUDA compiles to AMDGCN.

### 2.3 CUDA Compute Capability Cap & D3D11-CUDA Interop
1. **Compute Capability Cap:** `PhysX3Gpu_x64.dll` rejects any CUDA device reporting Compute Capability > `5.2`. Stock ZLUDA `v7-preview.28` reports virtual CC `8.8`.
2. **D3D11-CUDA Interop:** `cuD3D11*` interop APIs are unavailable on HIP.

**Solution:** `ArkhamKnightPhysXUnlock.asi` clamps `cuDeviceComputeCapability` and `cuDeviceGetAttribute` (`CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR` / `MINOR`) to `5.2`, patches `PhysX3Gpu_x64.dll` CC jump checks, forces `usingDedicatedPhysXGpuDLL -> 1` and non-interop mode (`ForceNoInterop=1`), keeps APEX/PhysX GPU dispatch enabled (`RouteZeroPtxApexToCpu=0`, `AllowPhysX3GpuDispatcher=1`), and injects a custom multi-threaded `WorkStealingCpuDispatcher` for CPU PhysX tasks.

### 2.4 The 45–115 s FleX Paper/Debris Freeze (Exact Forensic Root Cause & Fix)
- **Failure Matrix:**
  - Smoke alone on GPU = stable.
  - Paper/Debris alone = stable.
  - Smoke + Paper without Rain/Light Shafts = stable.
  - Smoke + Paper + Rain + Light Shafts = **100% reproducible freeze in 45–115 s**.
- **Hang Signature:** The main thread spin-polls `GetExitCodeThread` inside `amdhip64_7.dll!hipMemcpyHtoDAsync`, called from `GFSDK_DebrisRelease_x64.dll!flexUpdateSolver+0x1E3` → `+0xE283` (`flex.cu:4756`), while the HIP PAL `HostQueue` worker thread blocks in `WaitForMultipleObjects`.
- **Disassembly Trigger:** `GFSDK_DebrisRelease_x64.dll` has zero `cudaStreamCreate` imports and dispatches `cudaMemcpyAsync(..., stream=0)` from:
  - **Unpinned PE `.data` globals:** `+0xE283` (`mParticleLower`, 12 B from `0x1800531A8`) and `+0xE311` (`mParticleUpper`, 12 B from `0x180053198`).
  - **A 496-byte stack-local `gParams` buffer:** `+0xD14B` (`[rsp+0x50]`) immediately before function `ret`.
  Under concurrent HIP + D3D11 load, unpinned async H2D copies stall/deadlock `amdhip64_7.dll`'s host queue.
- **ZLUDA `cuCtxSetCurrent` Stack Growth:** Stock ZLUDA `v7-preview.28` pushes onto a thread-local `Vec` on every non-null `cuCtxSetCurrent` call instead of replacing the top-of-stack.
- **Primary Runtime Fix (`StageUnpinnedHtoDAsync=1` + `FixZludaCtxStackLeak=1`):**
  1. Captures FleX's CUDA context via `cuCtxSetCurrent` / `flexInit`. *(Critical detail: `cudart64_55.dll` never calls `cuCtxCreate_v2`; it obtains ZLUDA's Primary Context via `cuGetExportTable` GUID `6cfbd56b-f45b-4ae7-8987-d93912fd9df9` `CudartInterface`.)*
  2. Tracks pinned host allocations (`cuMemHostAlloc`, `cuMemAllocHost_v2`, `cuMemFreeHost`).
  3. Stages every unpinned async H2D upload on FleX's context through a **16 MB segmented pinned host ring buffer** with `CUevent` fences.
  4. Verified in live 4K benchmark + Batmobile destruction free-roam: staged `19,181` uploads (`~91.3 MB`) with `0` stalls and clean teardown.

---

## 3. Codebase Deep Dive

### 3.1 `src/nvapi_shim/nvapi_shim.cpp` (`nvapi64.dll`)

`nvapi_QueryInterface` responds strictly to the following 10 IDs:

| Query ID | Function | Purpose |
| :--- | :--- | :--- |
| `0x0150E828` | `NvAPI_Initialize` | Initializes shim |
| `0xD22BDD7E` | `NvAPI_Unload` | Unloads shim |
| `0x01053FA5` | `NvAPI_SYS_GetDriverAndBranchVersion` | Spoofs driver `56094` (`r560_00`) |
| `0xF951A4D1` | `NvAPI_GetDisplayDriverVersion` | Fills `NvDisplayDriverVersion` (140 B, generic `"AMD Radeon GPU (PhysX Bridge)"`) |
| `0x5786CC6E` | `NvAPI_GPU_CudaEnumComputeCapableGpus` | Fills `NvGpuCudaEnumComputeCapableGpus` (136 B x64, `gpuCount = 1`, `flags = 0x03`) |
| `0x6533EA3E` | `NvAPI_GetGPUIDfromPhysicalGPU` | Returns non-zero `gpuId = 0x0100` for `physxDevGetCudaOrdinal()` |
| `0x5380AD1A` | `NvAPI_GetPhysicalGPUFromGPUID` | Clears `*pPhysicalGpu = nullptr` (full pointer width) |
| `0x35C29134` | `NvAPI_GetAssociatedNvidiaDisplayHandle` | Returns virtual display handle for PhysX probe |
| `0x34EF9506` | `NvAPI_GetPhysicalGPUsFromDisplay` | Returns 1 virtual physical GPU handle |
| `0x6C2D048C` | `NvAPI_GetErrorMessage` | Formats NVAPI status text |

- **Logging:** Single-session `<USER>`-redacted log (`nvapi_shim.log`).
- **Debug Environment Variables:** `NVAPI_SHIM_DEDICATED` (overrides dedicated flag) and `NVAPI_SHIM_LOG_QUERIES` (logs all queried IDs).

### 3.2 `src/knight_asi/ArkhamKnightPhysXUnlock.cpp` (`ArkhamKnightPhysXUnlock.asi`)

#### Verified x64 ABI Constants (`Batman: Arkham Knight` `1.6.2.0`)
| Constant | Value | Verified Location |
| :--- | :--- | :--- |
| `kPxSceneDescCopySize` | `0xE0` | `PhysX3_x64` `0x180091820..0x180092F88` |
| `kPxSceneDescCpuDispatcherOffset` | `0x90` | `PxSceneDesc::cpuDispatcher` |
| `kPxSceneDescGpuDispatcherOffset` | `0x98` | `PxSceneDesc::gpuDispatcher` |
| `kPxPhysicsCreateSceneSlot` | `22` (`+0xB0`) | `NpPhysics` `0x18027DD90`, `BatmanAK` `0x14089B3A4` |
| `kNxApexSceneDescCopySize` | `0x20` | `ApexFramework` `0x18001EED0..0x18001F408`, `BatmanAK` `0x1406C5805` |
| `kNxApexSceneDescUseGpuOffset` | `0x1B` | Copied to `[ApexScene + 0x212]` at `0x18001F240` |
| `kNxApexSDKCreateSceneSlot` | `1` (`+0x08`) | `ApexSDK` `0x1800E2450` |
| `kPhysX3GpuCcMajorJmpRva` | `0x6DE3E` | `0F 8F E0 01 00 00` (`jg 0x18006E024`) |
| `kPhysX3GpuCcMinorJmpRva` | `0x6DE4A` | `0F 8F D4 01 00 00` (`jg 0x18006E024`) |

#### Core Subsystems
- **Early Module Hooking:** Uses `LdrRegisterDllNotification` + `MinHook` to attach hooks as soon as `PhysX3_x64.dll`, `PhysX3Gpu_x64.dll`, `ApexFramework_x64.dll`, `nvcuda.dll`, and `GFSDK_DebrisRelease_x64.dll` load.
- **`WorkStealingCpuDispatcher`:** When `WorkerThreads=0`, spawns `clamp(logicalCPUs - 2, 2, 24)` worker threads for CPU PhysX tasks.
- **CUDA Driver API Hooks:** 35 hooks on `nvcuda.dll` covering context management, memory allocation/copying, streams, events, texture objects, and kernel launches.
- **FleX Hooks:** 6 hooks on `GFSDK_DebrisRelease_x64.dll` (`flexInit`, `flexUpdateSolver`, `flexSetConvexes`, `flexSetTriangles`, `flexDestroySolver`, `flexShutdown`), using 16-arg `FlexFwd16_t` forwarding for 14-arg `float4`-stride `flexSetConvexes` and `flexSetTriangles`.
- **`StageHtoDAsyncChunked`:** 16 MB segmented pinned host staging ring with `CUevent` fences; drains and destroys cleanly on `flexDestroySolver` / `flexShutdown` / DLL unload.
- **`DeferFlexGpuFree` (`safe-deferred-free.ini`):** Event-fenced retirement queue for `cuTexObjectDestroy` and `cuMemFree_v2` during mid-traversal `flexSetConvexes` / `flexSetTriangles` updates.
- **Lock-Free Flight Recorder:** `2048`-entry ring buffer + `64`-slot per-thread active call table + `2.5 s` `[FLIGHT-WATCHDOG]` auto-flushing stall monitor.
- **Privacy Path Redactor:** `RedactUserPathsA` masks `%USERPROFILE%` and `:\Users\<name>` → `<USER>` in all log output.

---

## 4. Configuration Matrix (`ArkhamKnightPhysXUnlock.ini` & Game Configs)

### 4.1 `[ArkhamKnightPhysXUnlock]` INI Keys

| Key | C++ Default | `default.ini` | `safe-deferred-free.ini` | `diagnostic.ini` |
| :--- | :---: | :---: | :---: | :---: |
| `WorkerThreads` | `0` | `0` | `0` | `0` |
| `ClampCudaComputeCapability` | `1` | `1` | `1` | `1` |
| `ForceNoInterop` | `1` | `1` | `1` | `1` |
| `RouteZeroPtxApexToCpu` | `0` | `0` | `0` | `0` |
| `AllowPhysX3GpuDispatcher` | `1` | `1` | `1` | `1` |
| `EnableLog` | `1` | `1` | `1` | `1` |
| `AppendLog` | `0` | `0` | `0` | `1` |
| `ProfileApexTasks` | `0` | `0` | `0` | `0` |
| `HookApexRenderDiag` | `0` | `0` | `0` | `0` |
| `IsolateNullAndDefaultStreams` | `0` | `0` | `0` | `0` |
| `StageUnpinnedHtoDAsync` | `1` | `1` | `1` | `1` |
| `DeferFlexGpuFree` | `0` | `0` | `1` | `0` |
| `FixZludaCtxStackLeak` | `1` | `1` | `1` | `1` |
| `SyncBeforeFlexCollisionUpdate` | `0` | `0` | `0` | `0` |
| `SerializeHipSubmissions` | `0` | `0` | `0` | `0` |
| `CudaFlightRecorder` | `1` | `1` | `1` | `1` |

> **Warning on `IsolateNullAndDefaultStreams=0`:** Forcing `PhysX3Gpu_x64.dll`'s 4 `Flags=0` streams to `CU_STREAM_NON_BLOCKING` can break `PhysX3Gpu`'s implicit stream-0 ordering. Keep `IsolateNullAndDefaultStreams=0` unless explicitly investigating stream behavior.

### 4.2 Game INI Keys Modified by `Install.ps1`
- `BMGame\Config\BmEngine.ini` (UTF-16LE BOM `FF FE` preserved):
  - `PhysXLevel=7`
  - `PhysXGpuHeapSize=256`
  - `PhysXMeshCacheSize=64`
  - `bDisablePhysXHardwareSupport=False`
- `BMGame\Config\BmSystemSettings.ini`:
  - `bEnableInteractiveSmoke=True`, `bDefaultEnableInteractiveSmoke=True`
  - `bEnableInteractivePaperDebris=True`, `bDefaultEnableInteractivePaperDebris=True`
  - `bEnableRainFX=True`, `bDefaultEnableRainFX=True`
  - `bEnableVolumetricLighting=True`, `bDefaultEnableVolumetricLighting=True`

---

## 5. Build System, Dependencies & Integrity

- **`build.bat`:** Uses `vswhere.exe` to locate MSVC, compiles with `/O2 /MT /Z7 /BREPRO`, and links without `/DEBUG` for deterministic builds with zero `.pdb` paths.
- **Upstream Dependencies:**
  - **ZLUDA `v7-preview.28`** (`nvcuda.dll`, SHA-256 `652166E7…`)
  - **Ultimate ASI Loader x64** (`dinput8.dll`, SHA-256 `C4248C3C…`)
  - **MinHook** + **HDE64**
- **Compatibility Warning:** Do **not** substitute older Linux/Proton ZLUDA forks (e.g., `v7-preview.23`-based builds); they abort with `0xC0000409` (`__fastfail(7)`) inside `cuModuleLoadFatBinary` during `PhysX3Gpu_x64` initialization.

---

## 6. Debugging, Known Gaps & Extension Guide

### 6.1 Diagnostic Workflow
- Switch profiles via `scripts\Install.ps1 -Profile diagnostic` (`AppendLog=1`) or `-Profile safe` (`DeferFlexGpuFree=1`).
- Inspect `ArkhamKnightPhysXUnlock.log` for `[FLEX-FIX SUMMARY]` (staged upload count/bytes) and `[FLIGHT-WATCHDOG] STALL DETECTED` (active CUDA/FleX call stack at time of hang).

### 6.2 Deeper Architecture Notes for Future RDNA 1/2/3 Investigation
- **Compiler / PTX Layer (ZLUDA `v7-preview.28`):** Watch for CUB 1.0.2 `RadixSort` shared-memory WAR barriers (`sort.cu` / APEX `IOFX_*radixSort*`), divergent `shfl` (`ds_bpermute`) inactive-lane zeroing, legacy `CUtexref` per-launch rebind `SyncAllStreams` overhead, and ROCclr `AMD_OPT_FLUSH=0`.
- **Alternative FleX Backend:** `GFSDK_DebrisRelease_x64.dll` exports 47 pure-C `flex*` functions (16 delay-imported by `BatmanAK.exe`, 18 imported by `GFSDK_DebrisExtRelease_x64.dll`, zero CUDA/D3D interop pointers — all host buffers), making a native Direct3D 11 DirectCompute adapter onto official `NvFlexReleaseD3D_x64.dll` viable if any GPU architecture requires decoupling FleX from ZLUDA completely.

### 6.3 Cross-Title Note (*Batman: Arkham Origins*)
PhysX `9.23.1019` registers 32-bit GUID `{56C8B958-C577-4BC6-AEB7-4F8D3BB436C7}` (`APEX 1.3.0.4`). Running `Install.ps1 -GuardOrigins` as Administrator sets `Enabled=0` (`REG_DWORD`) on that `WOW6432Node` key so *Arkham Origins* keeps its local PhysX DLLs, without affecting *Arkham Knight*'s 64-bit GUID (`{351C9090-206D-4915-AF80-86C5F4F22ECD}`).
