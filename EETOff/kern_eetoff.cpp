//
//  kern_eetoff.cpp
//  EETOff.kext
//
// At boot and after every wake, read-modify-writes MSR_POWER_CTL (0x1FC):
// - sets bit 19 (Energy Efficient Turbo disable), so single-core turbo reaches ratio 41-42 instead of the ~3.7 GHz
//   EET picks, at the cost of more heat. Boot-arg -eeton leaves EET enabled;
// - clears bit 0 (bidirectional PROCHOT), so the platform cannot pin the CPU to its lowest ratio through PROCHOT#.
//   Boot-arg -eetprochot keeps it.
// Both bits are restored when the kext stops. Boot-arg -eetoff disables the whole kext.
//
// MSRs are touched only after CPUID confirms an Intel family 6 KBL/CFL/WHL/CML core, where they exist (reading a
// missing MSR #GPs and panics; that is how VoltageShift panicked here).
//
// 0.4.0 removed the 0.3.x MMIO power-limit sync (MCHBAR + 0x59A0): 0.3.0 panicked at boot mapping it.
//

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <pexpert/pexpert.h>

#include "eet_logic.hpp"

static inline uint64_t readMsr(uint32_t msr) {
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

static inline void writeMsr(uint32_t msr, uint64_t value) {
    asm volatile("wrmsr" : : "c"(msr), "a"(static_cast<uint32_t>(value)), "d"(static_cast<uint32_t>(value >> 32)));
}

static inline void cpuid(uint32_t leaf, uint32_t &a, uint32_t &b, uint32_t &c, uint32_t &d) {
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(0));
}

class EETOff : public IOService {
    OSDeclareDefaultStructors(EETOff)

    IONotifier *wakeNotifier {nullptr};
    uint64_t original {0};
    bool touched {false};
    bool eetOff {true};
    bool prochotOff {true};

    static IOReturn powerHandler(void *target, void *, UInt32 messageType, IOService *, void *, vm_size_t);
    void apply(const char *when);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(EETOff, IOService)

void EETOff::apply(const char *when) {
    uint64_t now = readMsr(kMsrPowerCtl), target = eetTargetValue(now, eetOff, prochotOff);
    if (target == now)
        return;
    writeMsr(kMsrPowerCtl, target);
    IOLog("EETOff: %s: POWER_CTL 0x%llx -> 0x%llx\n", when, now, readMsr(kMsrPowerCtl));
}

IOReturn EETOff::powerHandler(void *target, void *, UInt32 messageType, IOService *, void *, vm_size_t) {
    // POWER_CTL is package-scoped, so one write on whichever CPU runs this is enough.
    if (messageType == kIOMessageSystemHasPoweredOn)
        static_cast<EETOff *>(target)->apply("wake");
    return kIOReturnSuccess;
}

bool EETOff::start(IOService *provider) {
    if (!IOService::start(provider))
        return false;

    char arg[8];
    if (PE_parse_boot_argn("-eetoff", arg, sizeof(arg))) {
        IOLog("EETOff: disabled by -eetoff\n");
        return false;
    }

    uint32_t a, b, c, d;
    cpuid(0, a, b, c, d);
    bool intel = b == 0x756E6547 && d == 0x49656E69 && c == 0x6C65746E;  // "GenuineIntel"
    cpuid(1, a, b, c, d);
    if (!eetCpuSupported(intel, cpuidFamily(a), cpuidModel(a))) {
        IOLog("EETOff: unsupported CPU (cpuid 0x%x), not touching MSRs\n", a);
        return false;
    }

    // Without wake notifications EET would silently return after sleep, so do nothing at all then.
    wakeNotifier = registerPrioritySleepWakeInterest(powerHandler, this);
    if (wakeNotifier == nullptr) {
        IOLog("EETOff: cannot register for wake notifications, not touching MSRs\n");
        return false;
    }
    eetOff = !PE_parse_boot_argn("-eeton", arg, sizeof(arg));
    prochotOff = !PE_parse_boot_argn("-eetprochot", arg, sizeof(arg));
    original = readMsr(kMsrPowerCtl);
    touched = true;
    apply("boot");
    setProperty("EET", eetOff ? "disabled" : "kept");
    setProperty("BD PROCHOT", prochotOff ? "disabled" : "kept");
    registerService();
    return true;
}

void EETOff::stop(IOService *provider) {
    if (wakeNotifier != nullptr) {
        wakeNotifier->remove();
        wakeNotifier = nullptr;
    }
    if (touched) {
        uint64_t now = readMsr(kMsrPowerCtl), back = eetRestoredValue(now, original);
        if (back != now)
            writeMsr(kMsrPowerCtl, back);
    }
    IOService::stop(provider);
}
