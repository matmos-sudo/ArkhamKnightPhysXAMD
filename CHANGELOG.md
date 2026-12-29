# Changelog

## v0.9.0-beta (2026-12-29)

Initial public beta release.

### Highlights
- Unlocks all four NVIDIA GameWorks PhysX effects (**Interactive Smoke/Fog**, **Interactive Paper/Debris**, **Enhanced Rain**, and **Enhanced Light Shafts**) on AMD Radeon GPUs via ZLUDA (`v7-preview.28`) and a minimal `nvapi64.dll` PhysX capability bridge.
- Fixes the mid-game Paper/Debris freeze by staging memory uploads safely for AMD's HIP runtime and running CPU PhysX tasks across multiple threads.
- Adds one-click batch/PowerShell tools: `Check-My-PC.bat`, `Install.bat`, `Uninstall.bat`, and `Collect-Bug-Report.bat`.
- Includes `default`, `safe`, and `diagnostic` configuration profiles, automatic config backup/restore, and an optional `-GuardOrigins` flag for *Batman: Arkham Origins* players.

### Known Scope & Testing Status
- Verified on **AMD Radeon RX 9070 XT (RDNA 4) + Ryzen 7 5700X3D, Windows 11** (full in-game benchmark + 5-minute Batmobile destruction free-roam with all 4 GameWorks options ON).
- Seeking community test reports on **RX 5000 / 6000 / 7000 / 9000 (RDNA 1–4)** across **Steam, Epic Games Store, and GOG**, as well as longer 30–60 minute story sessions.
