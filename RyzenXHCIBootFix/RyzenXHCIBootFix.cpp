//
//  RyzenXHCIBootFix.cpp
//  RyzenXHCIBootFix
//
//  For each matching AMD xHCI controller this runs at match time, before
//  Apple's AppleUSBXHCIPCI:
//    1. claim the controller for the OS (USB Legacy Support capability) and
//       switch the firmware's USB SMIs off. This is done even if the firmware
//       does not hold it: OpenCore's ReleaseUsbOwnership clears both owner
//       bits, which leaves the controller with no owner at all.
//    2. halt the controller (stops any transfer still running)
//    3. switch PCI bus mastering off, so the controller cannot write to
//       memory macOS now owns
//    4. reset it (HCRST) and wait until it reports ready (CNR clear)
//    5. clear leftover status bits on the controller and on every port
//    6. check that the OS still owns the controller, claim it again if not,
//       and make sure the SMIs are still off
//    7. return nullptr from probe(), so Apple's driver attaches normally;
//       it turns bus mastering back on itself
//
//  If a USB host controller driver is already attached, nothing is touched.
//
//  Boot-arg:
//    -ryzenxhcioff   do nothing at all (safety switch)
//
//  Results are published on the controller's PCI node in ioreg as the
//  "RyzenXHCIBootFix" dictionary: the latest run at the top level, "Runs" as
//  a counter, and the first run under "First run" if there was more than one.
//
//  Copyright (c) 2026 brkbrlz16. MIT License, see LICENSE.
//

#include "RyzenXHCIBootFix.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>

#define super IOService
OSDefineMetaClassAndStructors(RyzenXHCIBootFix, IOService)

static const char *const kVersion  = "1.3.0";
static const char *const kPropName = "RyzenXHCIBootFix";

// ---------------------------------------------------------------------------
// xHCI register layout (xHCI spec 1.2)
// ---------------------------------------------------------------------------

// Capability registers (offsets from BAR0)
static constexpr uint32_t kCapLength    = 0x00;  // low byte: CAPLENGTH
static constexpr uint32_t kHcsParams1   = 0x04;  // bits 31:24 MaxPorts
static constexpr uint32_t kHccParams1   = 0x10;  // bits 31:16 xECP (dwords)

// Operational registers (offsets from BAR0 + CAPLENGTH)
static constexpr uint32_t kUsbCmd       = 0x00;
static constexpr uint32_t kUsbSts       = 0x04;
static constexpr uint32_t kPortScBase   = 0x400;
static constexpr uint32_t kPortStride   = 0x10;

// USBCMD
static constexpr uint32_t kCmdRun       = 1u << 0;
static constexpr uint32_t kCmdReset     = 1u << 1;

// USBSTS
static constexpr uint32_t kStsHalted    = 1u << 0;
static constexpr uint32_t kStsCNR       = 1u << 11;
// RW1C bits: HSE, EINT, PCD, SRE
static constexpr uint32_t kStsClearable = (1u << 2) | (1u << 3) | (1u << 4) | (1u << 10);

// PORTSC (same masks Linux uses in xhci_port_state_to_neutral)
static constexpr uint32_t kPortRO       = (1u << 0) | (1u << 3) | (0xFu << 10) | (1u << 30);
static constexpr uint32_t kPortRWS      = (0xFu << 5) | (1u << 9) | (0x3u << 14) | (0x7u << 25);
static constexpr uint32_t kPortChanges  = 0x7Fu << 17;  // CSC PEC WRC OCC PRC PLC CEC (RW1C)

// USB Legacy Support extended capability
static constexpr uint32_t kExtCapLegacy = 1;
static constexpr uint32_t kLegBiosOwned = 1u << 16;
static constexpr uint32_t kLegOsOwned   = 1u << 24;
// USBLEGCTLSTS: keep only the reserved bits, clear every SMI enable,
// then write 1 to the three SMI status bits (Linux: XHCI_LEGACY_DISABLE_SMI)
static constexpr uint32_t kLegCtlKeep   = (0x7u << 1) | (0xFFu << 5) | (0x7u << 17);
static constexpr uint32_t kLegCtlEvents = 0x7u << 29;

// Timeouts in microseconds
static constexpr uint32_t kHandoffTimeout = 1000000;  // 1 s
static constexpr uint32_t kHaltTimeout    = 100000;   // 100 ms (spec: 16 ms)
static constexpr uint32_t kResetTimeout   = 1000000;  // 1 s

// ---------------------------------------------------------------------------
// MMIO helpers
// ---------------------------------------------------------------------------

static inline uint32_t rd32(volatile uint8_t *base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

static inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
}

// Polls (reg & mask) == want. Returns false on timeout or if the
// controller reads back as all ones (gone / not decoding).
static bool waitFor(volatile uint8_t *base, uint32_t off, uint32_t mask,
                    uint32_t want, uint32_t timeoutUs, uint32_t *elapsedUs) {
    uint32_t t = 0;
    for (;;) {
        uint32_t v = rd32(base, off);
        if (v == 0xFFFFFFFFu) {
            if (elapsedUs) *elapsedUs = t;
            return false;
        }
        if ((v & mask) == want) {
            if (elapsedUs) *elapsedUs = t;
            return true;
        }
        if (t >= timeoutUs) {
            if (elapsedUs) *elapsedUs = t;
            return false;
        }
        IODelay(50);
        t += 50;
    }
}

// ---------------------------------------------------------------------------
// ioreg result helpers
// ---------------------------------------------------------------------------

static void putNum(OSDictionary *d, const char *key, uint64_t val) {
    OSNumber *n = OSNumber::withNumber(val, 64);
    if (n) {
        d->setObject(key, n);
        n->release();
    }
}

static void putBool(OSDictionary *d, const char *key, bool val) {
    d->setObject(key, val ? kOSBooleanTrue : kOSBooleanFalse);
}

static void putStr(OSDictionary *d, const char *key, const char *val) {
    OSString *s = OSString::withCString(val);
    if (s) {
        d->setObject(key, s);
        s->release();
    }
}

// Registers go out as hex text. ioreg shows 32-bit numbers with the top bit
// set as huge sign-extended decimals.
static void putHex(OSDictionary *d, const char *key, uint32_t val) {
    char buf[16];
    snprintf(buf, sizeof(buf), "0x%08x", val);
    putStr(d, key, buf);
}

static uint64_t uptimeUs() {
    uint64_t abs = 0, ns = 0;
    clock_get_uptime(&abs);
    absolutetime_to_nanoseconds(abs, &ns);
    return ns / 1000;
}

// Publishes this run on the PCI node. Never loses the first run: macOS can
// match a device more than once, and the first report is the one that shows
// the state the firmware or bootloader left behind.
static void publish(IOPCIDevice *pci, OSDictionary *res, const char *result) {
    putStr(res, "Result", result);

    uint64_t runs = 1;
    OSObject *oldObj = pci->copyProperty(kPropName);
    OSDictionary *old = OSDynamicCast(OSDictionary, oldObj);
    if (old) {
        OSNumber *n = OSDynamicCast(OSNumber, old->getObject("Runs"));
        runs = (n ? n->unsigned64BitValue() : 1) + 1;
        OSDictionary *first = OSDynamicCast(OSDictionary, old->getObject("First run"));
        res->setObject("First run", first ? first : old);
    }
    if (oldObj)
        oldObj->release();

    putNum(res, "Runs", runs);
    pci->setProperty(kPropName, res);
}

// ---------------------------------------------------------------------------
// Ownership (USB Legacy Support capability)
// ---------------------------------------------------------------------------

// Returns the offset of USBLEGSUP from BAR0, or 0 if there is none.
static uint32_t findLegacyCap(volatile uint8_t *base, uint64_t barLen) {
    uint32_t off = ((rd32(base, kHccParams1) >> 16) & 0xFFFF) << 2;
    for (int guard = 0; off != 0 && off + 8 <= barLen && guard < 64; guard++) {
        uint32_t v = rd32(base, off);
        if (v == 0xFFFFFFFFu)
            break;
        if ((v & 0xFF) == kExtCapLegacy)
            return off;
        uint32_t next = (v >> 8) & 0xFF;
        if (next == 0)
            break;
        off += next << 2;
    }
    return 0;
}

static inline bool osOwnsIt(uint32_t legsup) {
    return (legsup & (kLegBiosOwned | kLegOsOwned)) == kLegOsOwned;
}

// Makes the OS the only owner. Returns false if the firmware did not let go
// in time; ownership is then taken anyway, like Linux does.
static bool claimOwnership(volatile uint8_t *base, uint32_t off, uint32_t *elapsedUs) {
    *elapsedUs = 0;
    uint32_t v = rd32(base, off);
    if (osOwnsIt(v))
        return true;

    wr32(base, off, v | kLegOsOwned);
    if (waitFor(base, off, kLegBiosOwned | kLegOsOwned, kLegOsOwned,
                kHandoffTimeout, elapsedUs))
        return true;

    v = rd32(base, off);
    if (v != 0xFFFFFFFFu)
        wr32(base, off, (v & ~kLegBiosOwned) | kLegOsOwned);
    return false;
}

// Clears every SMI enable and the three SMI status bits.
static void disableSmis(volatile uint8_t *base, uint32_t off) {
    uint32_t ctl = rd32(base, off + 4);
    if (ctl != 0xFFFFFFFFu)
        wr32(base, off + 4, (ctl & kLegCtlKeep) | kLegCtlEvents);
}

// True if a USB host controller driver (Apple's, or any other built on the
// same class) already sits on this PCI device.
static bool hasHostDriver(IOPCIDevice *pci) {
    bool found = false;
    OSIterator *it = pci->getClientIterator();
    if (it) {
        while (OSObject *o = it->getNextObject()) {
            if (o->metaCast("AppleUSBHostController")) {
                found = true;
                break;
            }
        }
        it->release();
    }
    return found;
}

// ---------------------------------------------------------------------------
// probe
// ---------------------------------------------------------------------------

IOService *RyzenXHCIBootFix::probe(IOService *provider, SInt32 *score) {
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci)
        return nullptr;

    OSDictionary *res = OSDictionary::withCapacity(32);
    if (!res)
        return nullptr;

    uint64_t startUs = uptimeUs();
    putStr(res, "Version", kVersion);
    putNum(res, "Uptime us", startUs);

    char arg[8];
    if (PE_parse_boot_argn("-ryzenxhcioff", arg, sizeof(arg))) {
        publish(pci, res, "skipped (-ryzenxhcioff)");
        res->release();
        return nullptr;
    }

    // Only touch AMD xHCI functions, even if someone adds a foreign ID
    // to the personality.
    UInt16 vendor = pci->configRead16(kIOPCIConfigVendorID);
    UInt16 device = pci->configRead16(kIOPCIConfigDeviceID);
    char id[16];
    snprintf(id, sizeof(id), "%04x:%04x", vendor, device);
    putStr(res, "PCI ID", id);
    if (vendor != 0x1022) {
        publish(pci, res, "skipped (not AMD)");
        res->release();
        return nullptr;
    }

    // Never reset a controller under a driver that is already using it.
    if (hasHostDriver(pci)) {
        publish(pci, res, "skipped (driver already attached)");
        res->release();
        return nullptr;
    }

    UInt16 pciCmdBefore = pci->configRead16(kIOPCIConfigCommand);
    putHex(res, "PCI COMMAND before", pciCmdBefore);

    pci->setMemoryEnable(true);

    IOMemoryMap *map = pci->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
    if (!map) {
        publish(pci, res, "failed (cannot map BAR0)");
        res->release();
        return nullptr;
    }

    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    uint64_t barLen = map->getLength();

    uint32_t cap0 = rd32(base, kCapLength);
    if (cap0 == 0xFFFFFFFFu) {
        publish(pci, res, "failed (registers read all ones)");
        res->release();
        map->release();
        return nullptr;
    }

    uint32_t capLen   = cap0 & 0xFF;
    uint32_t maxPorts = (rd32(base, kHcsParams1) >> 24) & 0xFF;
    volatile uint8_t *op = base + capLen;

    putNum(res, "MaxPorts", maxPorts);

    // State as found, read before anything is changed.
    uint32_t cmd = rd32(op, kUsbCmd);
    uint32_t sts = rd32(op, kUsbSts);
    putHex(res, "USBCMD before", cmd);
    putHex(res, "USBSTS before", sts);
    putBool(res, "Was running", (cmd & kCmdRun) != 0);

    // --- 1. claim ownership, SMIs off ---------------------------------------
    uint32_t leg = findLegacyCap(base, barLen);
    putBool(res, "Legacy capability found", leg != 0);
    if (leg) {
        uint32_t v = rd32(base, leg);
        putHex(res, "Legacy SUP before", v);
        putHex(res, "Legacy CTLSTS before", rd32(base, leg + 4));
        putStr(res, "Owner before",
               (v & kLegBiosOwned) ? ((v & kLegOsOwned) ? "both" : "BIOS")
                                   : ((v & kLegOsOwned) ? "OS" : "none"));

        uint32_t t = 0;
        putBool(res, "Legacy handoff OK", claimOwnership(base, leg, &t));
        putNum(res, "Legacy handoff us", t);
        disableSmis(base, leg);
        putHex(res, "Legacy SUP claimed", rd32(base, leg));
    }

    // --- 2. halt ------------------------------------------------------------
    // Read again: the firmware may have stopped the controller on handoff.
    cmd = rd32(op, kUsbCmd);
    sts = rd32(op, kUsbSts);
    bool halted = (sts & kStsHalted) != 0;
    uint32_t haltUs = 0;
    if (!halted) {
        wr32(op, kUsbCmd, cmd & ~kCmdRun);
        halted = waitFor(op, kUsbSts, kStsHalted, kStsHalted, kHaltTimeout, &haltUs);
    }
    putBool(res, "Halted", halted);
    putNum(res, "Halt us", haltUs);

    // --- 3. bus mastering off -----------------------------------------------
    // Done after the halt so the controller could finish cleanly, and even
    // if the halt timed out, so DMA stops either way. Other bits are kept;
    // memory space stays on for the register accesses below.
    UInt16 pciCmd = pci->configRead16(kIOPCIConfigCommand);
    pci->configWrite16(kIOPCIConfigCommand,
                       static_cast<UInt16>((pciCmd & ~kIOPCICommandBusMaster) | kIOPCICommandMemorySpace));
    putHex(res, "PCI COMMAND after", pci->configRead16(kIOPCIConfigCommand));

    // --- 4. reset -----------------------------------------------------------
    // Only reset a halted controller (the spec forbids HCRST while running).
    bool resetOk = false;
    uint32_t resetUs = 0, readyUs = 0;
    if (halted) {
        wr32(op, kUsbCmd, rd32(op, kUsbCmd) | kCmdReset);
        // Some xHCs hang if their registers are touched right after HCRST.
        IOSleep(2);
        resetOk = waitFor(op, kUsbCmd, kCmdReset, 0, kResetTimeout, &resetUs) &&
                  waitFor(op, kUsbSts, kStsCNR, 0, kResetTimeout, &readyUs);
    }
    putBool(res, "Reset OK", resetOk);
    putNum(res, "Reset us", resetUs + (halted ? 2000 : 0));
    putNum(res, "Ready us", readyUs);

    // --- 5. clear leftover status -------------------------------------------
    uint32_t portsCleared = 0;
    if (resetOk) {
        wr32(op, kUsbSts, kStsClearable);

        for (uint32_t i = 0; i < maxPorts; i++) {
            uint32_t poff = kPortScBase + i * kPortStride;
            if (capLen + poff + 4 > barLen)
                break;
            uint32_t ps = rd32(op, poff);
            if (ps == 0xFFFFFFFFu)
                break;
            uint32_t changes = ps & kPortChanges;
            if (changes) {
                uint32_t neutral = (ps & kPortRO) | (ps & kPortRWS);
                wr32(op, poff, neutral | changes);
                portsCleared++;
            }
        }
    }
    putNum(res, "Ports with changes cleared", portsCleared);

    // --- 6. is it still ours? -----------------------------------------------
    // Apple's driver gives up on the controller if it cannot get ownership,
    // so hand it over with the OS as the only owner.
    bool owned = true;
    if (leg) {
        uint32_t v = rd32(base, leg);
        putHex(res, "Legacy SUP after reset", v);
        putHex(res, "Legacy CTLSTS after reset", rd32(base, leg + 4));

        bool lost = !osOwnsIt(v);
        putBool(res, "Ownership lost in reset", lost);
        if (lost) {
            uint32_t t = 0;
            claimOwnership(base, leg, &t);
            putNum(res, "Reclaim us", t);
        }
        disableSmis(base, leg);

        v = rd32(base, leg);
        owned = osOwnsIt(v);
        putHex(res, "Legacy SUP final", v);
        putHex(res, "Legacy CTLSTS final", rd32(base, leg + 4));
    }
    putBool(res, "OS owns it", owned);

    putHex(res, "USBCMD after", rd32(op, kUsbCmd));
    putHex(res, "USBSTS after", rd32(op, kUsbSts));
    putNum(res, "Took us", uptimeUs() - startUs);

    publish(pci, res, !halted ? "halt timed out"
                    : !resetOk ? "reset timed out"
                    : !owned   ? "done, but not owned"
                               : "done");
    res->release();
    map->release();

    // Step aside: AppleUSBXHCIPCI is the next candidate.
    return nullptr;
}
