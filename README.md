# CASyncFix

> [!IMPORTANT]
> **Full SkyLight support for macOS 26.6 through 26.7.5 (Intel `x86_64` only).**
> Supported builds: `25G72` (26.6), `25G76` (26.6.1), `25G83` (26.6.2), `25G229` (26.7), `25G241` (26.7.1),
> `25G332` (26.7.2), `25G342` (26.7.3), `25G429` (26.7.4), and `25G450` (26.7.5).
> The QuartzCore patches use masked byte patterns that automatically handle struct offset changes across macOS 26
> builds (including 26.0-26.5.2 and future 26.7.6+ releases). On builds without a matching SkyLight profile, the
> SkyLight patches stay safely off. Check your build with `sw_vers -buildVersion` before installing, and keep a
> working EFI before updating macOS.

A [Lilu](https://github.com/acidanthera/Lilu) plugin that removes animation stutter in WindowServer on Intel
hackintoshes with an Intel iGPU (developed on a Dell Precision 5540, UHD 630, 60 Hz panel). Mission Control,
App Exposé, Genie/Scale minimize, Show Desktop, space swipes and live resize run at a steady frame rate in apps that
use Liquid Glass and vibrancy (Safari, Mail, Music, Weather...), which stock macOS drops to about 30 fps on these GPUs.
Windows keep updating their content while they are animated, moved or resized.

The kext patches code pages of the dyld shared cache in memory as they are paged in (a `_cs_validate_page` route,
the same mechanism as RestrictEvents and FeatureUnlock). Nothing on disk is modified, and removing the kext restores
stock behaviour on the next boot.

## What it patches

| Patch | Where | Matching | Default |
|---|---|---|---|
| Periodic CPU wait | QuartzCore `CA::OGL::new_metal_context` | masked byte pattern (offset-independent) | on |
| Mid-frame flushes | QuartzCore `CA::OGL::Context::Context` | masked byte pattern (offset-independent) | on (256) |
| Forced flatten during whole-window animations | SkyLight `ca_window_prep_ingestion_phase` + code cave | per-build `FzBuildProfile` (`25G72`-`25G450`) | on |
| Window freeze under overload | SkyLight, same cave | per-build `FzBuildProfile` (`25G72`-`25G450`) | off, not built in |
| Present ahead | SkyLight `CDDisplay::present_update` | per-build `FzBuildProfile` (`25G72`-`25G450`) | off, not built in |

### 1. Periodic CPU wait (`finish_every`)

On GPUs without `MTLGPUFamilyApple3` (every Intel, AMD and NVIDIA Mac), QuartzCore sets
`MetalContext::finish_every = 128`, and `MetalContext::set_surface` calls `finish()` (`waitUntilCompleted`) every 128
render-target switches. AppKit vibrancy and Liquid Glass switch targets about 1300 times per second during Genie or
Exposé, so WindowServer's main thread blocks about 10 times per second (18.7 ms each on average) and drops to 30 fps.
The patch sets the immediate to 0, which disables the periodic wait. Struct offsets (`0xcf5`/`0xcf8` on 26.0,
`0xd75`/`0xd78` on 26.3, `0xe35`/`0xe38` on 26.6-26.7.5) are matched dynamically with a constraint that the value
offset equals the flag offset + 3:

```
41 F6 87 <off1:u32> 04 75 0B 41 C7 87 <off1+3:u32> 80 00 00 00
                                                   ^^^^^^^^^^^ -> 00 00 00 00
```

### 2. Mid-frame flushes (`flush_every`)

`CA::OGL::Context::Context` sets `flush_every = 64`: the command buffer is committed every 64 render-target switches,
and on Intel each commit goes through the host GPU scheduler in the kernel (about 7% of WindowServer's main thread in
Mission Control). The default patch raises it to 256 using a masked pattern anchored on the preceding `1.0f` store
(`B8 00 00 80 3F`). `casyncflush=64` keeps the stock value, `0` commits only at the end of the frame.

### 3. Forced flatten (SkyLight)

SkyLight never flattens a window that has WindowServer-aware backdrops (the frontmost window of any app with active
glass), and unflattens a window whose content changes. During Mission Control, Exposé, Genie, space swipes, window
drags, Show Desktop and live resize it therefore re-renders whole layer trees every frame, while windows without glass
are drawn from a cached flattened image. At the point where every flatten decision converges, a single
build-independent blob (about `3.6 KB`) is copied into a verified `__TEXT` zero-tail code cave in the main dyld shared
cache, parameterized at runtime by the active build's `FzBuildProfile` (selected via `kern.osversion`). It forces
normal-level windows that are being animated, moved or resized as a whole to draw from their flattened image.

- Content stays live: every window keeps refreshing while it is animated or moved, at most one window per frame, taking
  turns. The time between two refreshes follows what the GPU keeps up with (between 6 and 30 per second in total,
  `flat_live.h`). `casyncflathz=N` (1-60) sets the most refreshes per second, `0` holds every change back until the window
  settles, as up to 0.9.1.
- Live resize is rendered directly. Only when 8 of 24 steps come late it draws from the image, refreshed 15 times per second
  (`casyncresizehz=N`). `casyncresizehz=61` keeps the old image until the resize pauses or ends, as up to 0.9.1 (like the
  "show window contents while dragging" option off on Windows), `0` keeps stock resize.

### 4. Window freeze and present ahead (off, not built in)

Experimental features kept for testing. The freeze measures window preparation time per frame and freezes the costliest
windows for 2 updates when the frame exceeds its budget (`casyncfreeze=2`, budget `casyncfreezems=N`, default 6 ms).
Present ahead presents each frame two refreshes after its CoreAnimation time (`casyncahead=1`, needs the freeze). On
the Intel path CoreDisplay ignores the present time, so it has no effect there. The live content code needs their room in
the code cave, so both options do nothing unless the blob is built with `FZ_FREEZE=1`, and that blob (about 4.8 KB) does not fit
the caves of the current profiles.

## Requirements

- **macOS 26.6-26.7.5** (`25G72`, `25G76`, `25G83`, `25G229`, `25G241`, `25G332`, `25G342`, `25G429`, `25G450`) for full SkyLight
  support; Intel CPU, Intel iGPU driving the display.
- On earlier or newer macOS 26 builds without a SkyLight profile, only the QuartzCore patches are active.
- Lilu 1.7.2 or newer.
- Recommended: [SharedCacheWire](https://github.com/trungkiengrxer/SharedCacheWire), loaded **last**.
  The shared cache is an APFS-compressed file: once a patched page is resident, an evicted neighbour in the same
  compression chunk can fail its hash check on page-in and the faulting process gets SIGBUS. SharedCacheWire hashes
  and dynamically wires any modified chunk, including the per-build code cave pages. This applies to every
  shared-cache patcher (WhateverGreen, RestrictEvents...), not only this one.

## Install (OpenCore)

1. Download `CASyncFix-<version>-RELEASE.zip` from [Releases](../../releases) and copy `CASyncFix.kext` to `EFI/OC/Kexts`.
2. Add it to `config.plist > Kernel > Add` **after Lilu and before SharedCacheWire** (which must stay last).
3. Reboot.

To disable temporarily, add the boot-arg `-casyncoff`. To remove, set `Enabled = false` or delete the entry.

## Boot-args

| Boot-arg | Values | Default |
|---|---|---|
| `-casyncoff` | disable the plugin | |
| `casyncflush=N` | `flush_every`: 64 = stock (not patched), 0 = end-of-frame only | 256 |
| `casyncglass=N` | forced flatten: 1 on, 0 off | 1 |
| `casyncflathz=N` | most content refreshes per second during animations, 0-60, 0 = frozen | 30 |
| `casyncresizehz=N` | live resize when the GPU is too slow to render it: 0 = never from the image, 1-60 = refresh rate of the image, 61 = always the old image until the resize pauses | 15 |
| `casyncfreeze=N` | window freeze: 0 off, 1 measure only, 2 on (only with a blob built with `FZ_FREEZE=1`) | 0 |
| `casyncfreezems=N` | freeze budget in ms (1-100) | 6 |
| `casyncahead=N` | present ahead: 1 on (needs `casyncfreeze=2` and that blob) | 0 |

## Verify

```bash
kextstat | grep -i casync
```

Check the patched bytes in memory (from a clone of this repository):

```bash
clang -O2 -framework QuartzCore -o tools/check_patch tools/check_patch.c && ./tools/check_patch
```

Expected: `finish_every immediate = 0 -> PATCHED`, `flush_every immediate = 256 -> PATCHED`, `freeze cave: blob present`
and `forced flatten: ... PATCHED`. The freeze and present-ahead lines say `stock` while those features are off.
`tools/check_patch.c` automatically selects the `FzBuildProfile` matching the running build (`sw_vers -buildVersion`).
If `forced flatten` says `stock` on a supported `25G` build, the kext did not load.

## Known costs

- While a window is forced flat, its content may lag some frames behind; the more windows change at once, the more.
- Tools that read other processes' memory (ReportCrash, Instruments) can be killed when they touch a patched shared-cache
  page. This is common to all shared-cache patchers.

## Build

Needs Xcode, the Lilu SDK (the `Contents/Resources` folder of a DEBUG `Lilu.kext`) and
[MacKernelSDK](https://github.com/acidanthera/MacKernelSDK):

```bash
LILU_SDK=/path/to/Lilu.kext/Contents/Resources KERNEL_SDK=/path/to/MacKernelSDK ./build.sh
```

Output: `build/CASyncFix.kext` (and `build/EETOff.kext`, see below).

## Tests

```bash
./Tests/run_all.sh
```

Runs every host test on an Intel Mac. Tests that read the real shared cache or call the live SkyLight run whenever
the current macOS build has a matching `FzBuildProfile` in `CASyncFix/freeze_sites.hpp`; `freeze_sites_test` also needs
the stock cache (boot once with `-casyncoff`), because file reads see the pages a loaded CASyncFix has already patched.

## CI and releases

`.github/workflows/build.yml` runs the tests and builds on every push and pull request (artifacts attached to the run).
On a push to `main`, if the version in `CASyncFix/Info.plist` (and `build.sh`) has no release yet, it creates the tag
`vX.Y.Z` and publishes a GitHub Release with `CASyncFix-X.Y.Z-RELEASE.zip` and its dSYM. To release, bump the version
and push.

## EETOff (experimental, not released)

`EETOff/` is a separate plain IOKit kext (no Lilu) for Intel CPUs with CPUID family 6, model 0x8E, 0x9E, 0xA5 or 0xA6
(Kaby Lake to Comet Lake). At boot and after every wake it read-modify-writes `MSR_POWER_CTL` (0x1FC):

- sets bit 19, Energy Efficient Turbo disable: single-core turbo reaches ratio 41-42 instead of about 3.7 GHz, at the
  cost of more heat. `-eeton` leaves EET enabled;
- clears bit 0, bidirectional PROCHOT: the platform (on Dell, the EC) can no longer pin the CPU to its lowest ratio
  through PROCHOT#. The CPU's own throttling at TjMax still works, but the EC's protection against VRM overheating and
  charger or battery overload is gone. `-eetprochot` keeps BD PROCHOT enabled.

Both bits are restored when the kext stops. `-eetoff` disables the kext. `ioreg -r -c EETOff -d1` shows the active
choices (`EET`, `BD PROCHOT`). Version 0.4.0 removed the 0.3.x MCHBAR MMIO power-limit sync, whose 0.3.0 version
panicked at boot. 0.4.0 booted fine; 0.4.2 has not been boot-tested. It is built by CI only to keep
it compiling and is not part of the releases. Use at your own risk.

## Layout

```
CASyncFix/           kext source; freeze_blob/ is the build-independent blob injected into the per-build cave
EETOff/              experimental EET kext
Tests/               host tests (run_all.sh)
tools/               extract_profile.py (generates FzBuildProfile entries for new macOS 26 builds),
                     check_patch, frame pacing scripts...
build.sh             builds both kexts
```

## Disclaimer

This patches Apple system code in memory. It is provided as is, without warranty. Keep a bootable fallback EFI.
