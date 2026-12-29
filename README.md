# Batman: Arkham Knight — AMD GameWorks PhysX Unlock (Beta)

An independent, unofficial fan mod that unlocks all four NVIDIA GameWorks PhysX effects (**Interactive Smoke/Fog**, **Interactive Paper/Debris**, **Enhanced Rain**, and **Enhanced Light Shafts**) on **AMD Radeon GPUs** and fixes the mid-game Paper/Debris freeze.

> **v0.9.0-beta Status:** Tested and verified on **AMD Radeon RX 9070 XT (RDNA 4) + Ryzen 7 5700X3D, Windows 11**  (all 4 GameWorks options ON).
> **Community Testing Needed:** We need test reports on **RX 5000 / 6000 / 7000 / 9000 (RDNA 1–4)** across **Steam, Epic Games Store, and GOG**

*This is an independent, unofficial fan mod — not affiliated with or endorsed by Warner Bros., Rocksteady, DC, NVIDIA, or AMD.*
---

## Requirements

- **OS:** 64-bit Windows 10 or Windows 11
- **GPU:** AMD Radeon RDNA GPU with up-to-date AMD Adrenalin drivers
- **PhysX Runtime:** - Official **[NVIDIA PhysX System Software 9.23.1019](https://www.nvidia.com/en-us/drivers/physx/physx-9-23-1019-driver/)** (free from NVIDIA — needed because the game's bundled 2015 files had GPU smoke shader code stripped out).
- **Game:** A legitimate copy of *Batman: Arkham Knight* (Steam, Epic Games Store, or GOG)

---

## Quick Install

1. Download and install official **[NVIDIA PhysX System Software 9.23.1019](https://www.nvidia.com/en-us/drivers/physx/physx-9-23-1019-driver/)**.
2. Download and extract the latest Release `.zip` (keep all extracted files together in one folder).
3. Double-click **`Check-My-PC.bat`** and wait for **`0 FAIL`**.
4. Close *Batman: Arkham Knight* and double-click **`Install.bat`** (automatically backs up your original config files and never overwrites an existing third-party `dinput8.dll`).
5. Launch the game and verify all 4 GameWorks settings are **ON** in the graphics menu.

**First-Launch Note:** **First launch pauses for about 15–30 seconds while GPU shaders compile and cache — please wait and don't force-close the game. Subsequent launches start normally.**

---

## Uninstall

1. Close *Batman: Arkham Knight*.
2. Double-click **`Uninstall.bat`** to restore your original settings and files.

---

## Troubleshooting

- **First-launch ~20 s pause:** Normal one-time GPU shader compilation and caching. Subsequent launches are fast.
- **Windows SmartScreen warning:** Unsigned community mods can trigger SmartScreen. Click **More info → Run anyway**, verify against `SHA256SUMS.txt`, or compile from source yourself using `build.bat`.
- **Freeze or crash on another GPU / long session:** Try the fallback profile by running:
  ```powershell
  powershell -ExecutionPolicy Bypass -File .\scripts\Install.ps1 -Profile safe
  ```
- **Also playing *Batman: Arkham Origins* on CPU PhysX:** Run `Install.ps1 -GuardOrigins` as Administrator so PhysX `9.23.1019` does not swap *Origins*' local PhysX DLLs.
- **Bug or hardware test report:** Double-click **`Collect-Bug-Report.bat`** and attach the generated redacted `bug_report.txt` to a GitHub Issue.

---

## How It Works

1. Official PhysX `9.23.1019` provides the missing GPU shader code for Interactive Smoke/Fog.
2. ZLUDA translates NVIDIA CUDA calls into AMD HIP so the game's GPU physics run on Radeon hardware.
3. A minimal `nvapi64.dll` bridge answers only PhysX capability checks while leaving Direct3D 11 rendering untouched on AMD's native driver.
4. The `.asi` plugin runs CPU PhysX tasks across multiple threads and stages Paper/Debris memory uploads safely so AMD's HIP runtime does not freeze.

---

## Credits, License & Contributing

**AI Assistance: Gemini, DeepSeek** 

Warm thanks to:
- **Andrzej Janik (`vosen`) & ZLUDA contributors** — ZLUDA (`v7-preview.28`)
- **ThirteenAG** — Ultimate ASI Loader (x64)
- **Tsuda Kageyu** — MinHook
- **Vyacheslav Patkov** — HDE64 (Hacker Disassembler Engine 64)

See [CREDITS.md](CREDITS.md) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for full attributions.

Licensed under the **MIT License** — see [LICENSE](LICENSE).

**Forks, improvements, ports, and hardware test reports are very welcome!**
