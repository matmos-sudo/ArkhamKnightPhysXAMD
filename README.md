# Batman: Arkham Knight — AMD GameWorks PhysX Unlock (Beta)

An independent, unofficial fan mod that unlocks all four NVIDIA GameWorks PhysX effects (**Interactive Smoke/Fog**, **Interactive Paper/Debris**, **Enhanced Rain**, and **Enhanced Light Shafts**) on **AMD Radeon GPUs** and fixes the mid-game Paper/Debris freeze.

> **v0.9.0-beta Status:** Tested and verified on **AMD Radeon RX 9070 XT (RDNA 4) + Ryzen 7 5700X3D, Windows 11**  (all 4 GameWorks options ON).
> **Community Testing Needed:** We need test reports on **RX 5000 / 6000 / 7000 / 9000 (RDNA 1–4)** across **Steam, Epic Games Store, and GOG**

*This is an independent, unofficial fan mod — not affiliated with or endorsed by Warner Bros., Rocksteady, DC, NVIDIA, or AMD.*
---

## Requirements

- 64-bit Windows 10 or 11.
- AMD Radeon RDNA GPU (RX 5000 / 6000 / 7000 / 9000 series) with up-to-date Adrenalin drivers.
- Official **[NVIDIA PhysX System Software 9.23.1019](https://www.nvidia.com/en-us/drivers/physx/physx-9-23-1019-driver/)** (free from NVIDIA — needed because the game's bundled 2015 files had GPU smoke shader code stripped out).
- A legitimate copy of *Batman: Arkham Knight* (Steam, Epic Games Store, or GOG).

## Performance (In-Game Benchmark)

Tested at **3840 × 2160 (4K)**, Fullscreen, High settings (16x AF, AA On, V-Sync Off) on **AMD Radeon RX 9070 XT + Ryzen 7 5700X3D (Windows 11)**:

| Setting | Min FPS | Avg FPS | Max FPS |
| :--- | ---: | ---: | ---: |
| **Default (No Mod)** — Rain & Light Shafts On, Smoke/Fog & Paper Debris Off | 97.56 | 192.40 | 285.28 |
| **With Mod (All 4 GameWorks On)** — Smoke/Fog, Paper Debris, Rain & Light Shafts On | 22.00 | 97.62 | 202.74 |

> **Note:** Interactive Smoke/Fog and Paper Debris are heavy GPU physics effects and carry a noticeable performance cost (~50% lower average FPS in this 4K test). These numbers are from the **built-in benchmark**, which packs a lot of simultaneous PhysX smoke and debris into a short stress scene — **real gameplay performance will differ** depending on your GPU, CPU, resolution, and how much smoke/debris is on screen at once.

## Install

First, download and install official **[NVIDIA PhysX System Software 9.23.1019](https://www.nvidia.com/en-us/drivers/physx/physx-9-23-1019-driver/)**.
> **Note:** It is recommended to verify the integrity of game files before installing this mod.

### Option A: Manual Install (No scripts required)
1. Download **[Ultimate ASI Loader (x64)](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases)** (`Ultimate-ASI-Loader_x64.zip`) and copy its `dinput8.dll` into your game's `Binaries\Win64\` folder. *(Skip this step if you already have a `dinput8.dll` ASI loader installed for other mods.)*
2. Download and extract the latest release ZIP from this page.
3. Copy these files into `<Batman Arkham Knight>\Binaries\Win64\`:
   - `zluda\nvcuda.dll` *(or download `v7-preview.28` directly from [vosen/ZLUDA Releases](https://github.com/vosen/ZLUDA/releases))*
   - `nvapi64.dll`
   - Create a `plugins\` folder inside `Binaries\Win64\` and copy `ArkhamKnightPhysXUnlock.asi` and `profiles\default.ini` (rename `default.ini` to `ArkhamKnightPhysXUnlock.ini`) into `Binaries\Win64\plugins\`.
4. Launch the game and turn all 4 NVIDIA GameWorks options **ON** in **Options → Graphics** *(if Interactive Smoke/Fog or Paper Debris stay off, open `BMGame\Config\BmEngine.ini` and set `PhysXLevel=7` and `bDisablePhysXHardwareSupport=False`)*.

### Option B: Automatic Installer (Optional)
1. Download and extract the latest release ZIP (keep all files together in one folder).
2. Double-click **`Check-My-PC.bat`** and wait for **0 FAIL**. *(You can safely ignore any `WARN` about Batman: Arkham Origins if you don't play Arkham Origins.)*
3. Close the game and double-click **`Install.bat`** (backs up your config files automatically and never overwrites an existing `dinput8.dll`).

> **First-Launch Note:** On the very first launch, the game may pause for **15–30 seconds** while GPU shaders compile and cache. Please wait and **do not force-close** — later launches start normally.

## Troubleshooting

- **Warning about *Batman: Arkham Origins*:** Safe to ignore if you don't play *Arkham Origins*. It is only a heads-up for people who have both games installed on the same PC, because PhysX `9.23.1019` updates a shared registry entry that Origins also reads.
- **First launch pauses for ~20 seconds:** Normal one-time shader compilation.
- **Windows SmartScreen warning:** Unsigned community mods often trigger SmartScreen. Click **More info → Run anyway**, verify `SHA256SUMS.txt`, or compile `ArkhamKnightPhysXUnlock.asi` and `nvapi64.dll` yourself with `build.bat` (or compare against the public GitHub Actions build).
- **Crash or freeze during long sessions on another GPU:** Try the fallback profile (`profiles\safe-deferred-free.ini`, renamed to `ArkhamKnightPhysXUnlock.ini` inside `Binaries\Win64\plugins\`).
- **Reporting a bug or hardware test:** Open an issue with your GPU model, AMD Adrenalin driver version, storefront, and `Binaries\Win64\ArkhamKnightPhysXUnlock.log` (the plugin automatically redacts your Windows username as `<USER>`).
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
For developers and AI-assisted modding/debugging, see [TECHNICAL.md](TECHNICAL.md) for the complete architecture, ABI offsets, hooks, and root-cause breakdown.
Licensed under the **MIT License** — see [LICENSE](LICENSE).

**Forks, improvements, ports, and hardware test reports are very welcome!**
