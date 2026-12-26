# CASyncFix 0.9.1

Adds full SkyLight profile support for **macOS 26.7.5 (`25G450`)** on Intel (`x86_64`) (thanks to @Bobbchten for the report and local testing in #1).

## What Changed

- Added verified `FzBuildProfile` for macOS 26.7.5 (`25G450`, cache UUID `15EFBEC1-B70E-3550-8738-788A10099514`), extracted from Apple's official OTA shared cache with all 15 symbols resolved, 7-subcache uniqueness verified, and a 4048 B `CoreUtils` `__TEXT` code cave (`0x7ff811eda030`).
- Updated host tests and documentation for 9 supported `25G` builds.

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
- macOS 26.7.5 (`25G450`)

On other macOS 26 builds without a SkyLight profile (such as `26.0`-`26.5.2` or future `26.7.6+` updates), the SkyLight patches stay safely off while the masked QuartzCore patches remain active when matched.

## Requirements & Install

- Intel (`x86_64`) Mac/hackintosh with an Intel iGPU driving the display.
- Lilu 1.7.2 or newer.
- Recommended: [SharedCacheWire](https://github.com/trungkiengrxer/SharedCacheWire), loaded **last** in `config.plist > Kernel > Add` (after Lilu and CASyncFix).
- Add `-casyncoff` to boot-args to disable the plugin. Keep a working fallback EFI before updating macOS.
