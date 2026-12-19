//
//  casync_patch.hpp
//  CASyncFix.kext
//
// Pure patch logic, shared by the kernel plugin and the host test.
//
// 1. finish_every. QuartzCore's CA::OGL::new_metal_context sets MetalContext::finish_every to 128 when
//    the GPU does not support MTLGPUFamilyApple3. MetalContext::set_surface then calls finish()
//    (waitUntilCompleted) every 128 render-target switches. Writing 0 disables that periodic wait.
//    The struct offsets shifted across macOS 26 builds (26.0: 0xcf5/0xcf8, 26.3: 0xd75/0xd78,
//    26.6/26.7.4: 0xe35/0xe38), so we match the invariant opcodes with off1 < 0x10000 and off2 == off1 + 3.
//
//   41 F6 87 <off1:u32> 04           test byte [r15+off1], 4      ; supportsFamily(Apple3)
//   75 0B                            jne  skip
//   41 C7 87 <off2:u32> 80 00 00 00  mov dword [r15+off2], 0x80
//
// 2. flush_every. CA::OGL::Context::Context sets flush_every (26.0: +0x3d8, 26.3-26.7.4: +0x3f8) to 64, and
//    set_surface commits the command buffer every 64 render-target switches. On Intel each commit goes through the
//    host GPU scheduler in the kernel; in Mission Control these mid-frame commits were ~7% of WindowServer's main
//    thread. A larger value (0 = only the end-of-frame commit) trades that CPU for a later GPU start inside the frame.
//    Including the preceding mov eax, 0x3f800000 (1.0f) makes the masked pattern unique across the entire shared cache.
//
//   B8 00 00 80 3F                   mov eax, 0x3f800000          ; 1.0f
//   89 87 <offA:u32>                 mov [rdi+offA], eax
//   C7 87 <offB:u32> 40 00 00 00     mov dword [rdi+offB], 64
//   C7 87 <offC:u32>                 mov dword [rdi+offC], ...
//

#ifndef casync_patch_hpp
#define casync_patch_hpp

#include <stddef.h>
#include <stdint.h>

static constexpr size_t caSyncLen = 21;
static constexpr size_t caSyncImmOffset = 17;  // the 4-byte immediate (128) inside finish_every

static constexpr size_t flushLen = 27;
static constexpr size_t flushImmOffset = 17;   // the 4-byte immediate (64) inside flush_every
static constexpr uint32_t flushStock = 64;

static constexpr uint32_t caMaxStructOffset = 0x10000;

static inline uint32_t caReadLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

static inline void caWriteLe32(uint8_t *p, uint32_t value) {
    for (size_t k = 0; k < 4; k++) p[k] = static_cast<uint8_t>(value >> (8 * k));
}

static inline bool caSyncMatchAt(const uint8_t *p) {
    if (p[0] != 0x41 || p[1] != 0xF6 || p[2] != 0x87 ||
        p[7] != 0x04 || p[8] != 0x75 || p[9] != 0x0B ||
        p[10] != 0x41 || p[11] != 0xC7 || p[12] != 0x87 ||
        p[17] != 0x80 || p[18] != 0x00 || p[19] != 0x00 || p[20] != 0x00)
        return false;
    uint32_t off1 = caReadLe32(p + 3);
    uint32_t off2 = caReadLe32(p + 13);
    return off1 < caMaxStructOffset && off2 == off1 + 3;
}

static inline bool flushMatchAt(const uint8_t *p) {
    if (p[0] != 0xB8 || p[1] != 0x00 || p[2] != 0x00 || p[3] != 0x80 || p[4] != 0x3F ||
        p[5] != 0x89 || p[6] != 0x87 || p[11] != 0xC7 || p[12] != 0x87 ||
        p[17] != 0x40 || p[18] != 0x00 || p[19] != 0x00 || p[20] != 0x00 ||
        p[21] != 0xC7 || p[22] != 0x87)
        return false;
    return caReadLe32(p + 7) < caMaxStructOffset &&
           caReadLe32(p + 13) < caMaxStructOffset &&
           caReadLe32(p + 23) < caMaxStructOffset;
}

template <size_t Len, uint8_t Lead0, uint8_t Lead1, bool (*Match)(const uint8_t *)>
static inline bool caFindMasked(const uint8_t *d, size_t n) {
    if (d == nullptr || n < Len) return false;
    const size_t end = n - Len;
    for (size_t i = 0; i <= end; i++)
        if (d[i] == Lead0 && d[i + 1] == Lead1 && Match(d + i)) return true;
    return false;
}

// Writes value as the little-endian 32-bit immediate at ImmOff inside every occurrence matching Match.
template <size_t Len, size_t ImmOff, uint8_t Lead0, uint8_t Lead1, bool (*Match)(const uint8_t *)>
static inline bool caPatchMaskedImm32(uint8_t *d, size_t n, uint32_t value) {
    if (d == nullptr || n < Len) return false;
    const size_t end = n - Len;
    bool patched = false;
    size_t i = 0;
    while (i <= end) {
        if (d[i] == Lead0 && d[i + 1] == Lead1 && Match(d + i)) {
            caWriteLe32(d + i + ImmOff, value);
            patched = true;
            if (end - i < Len) break;
            i += Len;
        } else {
            i++;
        }
    }
    return patched;
}

// True if the buffer holds the unpatched instruction sequence (cheap pre-check for the hot path).
static inline bool caSyncFindPattern(const uint8_t *d, size_t n) {
    return caFindMasked<caSyncLen, 0x41, 0xF6, caSyncMatchAt>(d, n);
}

// Zeroes the finish_every immediate of every occurrence; returns true if anything changed.
static inline bool caSyncPatch(uint8_t *d, size_t n) {
    return caPatchMaskedImm32<caSyncLen, caSyncImmOffset, 0x41, 0xF6, caSyncMatchAt>(d, n, 0);
}

static inline bool flushFindPattern(const uint8_t *d, size_t n) {
    return caFindMasked<flushLen, 0xB8, 0x00, flushMatchAt>(d, n);
}

// Sets flush_every to value; the stock value changes nothing.
static inline bool flushPatch(uint8_t *d, size_t n, uint32_t value) {
    if (value == flushStock) return false;
    return caPatchMaskedImm32<flushLen, flushImmOffset, 0xB8, 0x00, flushMatchAt>(d, n, value);
}

// Do NOT patch the raster-order-group gate (new_metal_context: test dl,1 ; je skip ; F6 C2 01 74 28 ...).
// Tried in 0.2.0: window corners showed squares of stale VRAM. The Intel driver drops fragment-shader texture
// writes into large textures that were render targets before (render compression), which CA's in-place copy
// relies on; no barrier or usage flag fixes it (tools/barriertest.swift, tools/fragwritetest.swift).

#endif /* casync_patch_hpp */
