# CASyncFix 0.9.0

Multi-build release adding full SkyLight and QuartzCore support across all `25G` releases of macOS 26 Tahoe (26.6 through 26.7.4) on Intel (`x86_64`).

## Supported Builds

Full support (QuartzCore `finish_every` + `flush_every`, plus SkyLight Forced Flatten, Window Freeze, and Present Ahead):

- macOS 26.6 (`25G72`)
- macOS 26.6.1 (`25G76`)
- macOS 26.6.2 (`25G83`)
- macOS 26.7 (`25G229`)
- macOS 26.7.1 (`25G241`)
- macOS 26.7.2 (`25G332`)
- macOS 26.7.3 (`25G342`)
- macOS 26.7.4 (`25G429`)

On other macOS 26 builds without a SkyLight profile (such as `26.0`-`26.5.2` or future `26.7.5+` updates), the SkyLight patches stay safely off while the masked QuartzCore patches remain active when matched.

## What Changed

- **Offset-independent QuartzCore patterns**: `finish_every` (`CA::OGL::new_metal_context`) and `flush_every` (`CA::OGL::Context::Context`) now use masked byte patterns that handle struct offset shifts across macOS 26 releases with zero false positives across the full shared cache.
- **Single build-independent injected blob**: All 15 runtime symbol deltas, stack spill offset, and 12 internal struct offsets now live in `FzConfig` (read through `volatile`), keeping the blob at `3136 B` (`3424 B` probe build) with zero relocations, zero undefined symbols, and `__TEXT`-only sections. Supports both `%r14` and `%rbx` backing-record registers and 2 or 3 `prepare_coreanimation` call sites.
- **Per-build `FzBuildProfile` table & runtime selection**: Profiles are resolved automatically at boot from `kern.osversion` via a 3-state atomic CAS latch (with torn-read protection and bounded waiter spin). Each build uses a verified `__TEXT` zero-tail code cave in the main dyld shared cache (`libwebrtc.dylib`, `libJP2.dylib`, or `CoreUtils`, 3616-4048 B) with a unique 16-byte signature across all 7 shared-cache files and a guaranteed guard byte before `caveStart`.
- **Profile extractor tool (`tools/extract_profile.py`)**: Extracts and verifies `FzBuildProfile` entries directly from local shared caches or Apple OTA `cryptex-system-x86_64` payloads (including 7-subcache uniqueness scanning, `rel32` reachability, 4 KB page-boundary checks, and hardcoded offset assertions) to simplify adding future builds.
- **Verification tool & tests**: Updated `tools/check_patch.c` and the host test suite to operate dynamically across all shipped `FzBuildProfile` entries.

## Requirements & Install

- Intel (`x86_64`) Mac/hackintosh with an Intel iGPU driving the display.
- Lilu 1.7.2 or newer.
- Recommended: [SharedCacheWire](https://github.com/trungkiengrxer/SharedCacheWire), loaded **last** in `config.plist > Kernel > Add` (after Lilu and CASyncFix).
- Add `-casyncoff` to boot-args to disable the plugin. Keep a working fallback EFI before updating macOS.
