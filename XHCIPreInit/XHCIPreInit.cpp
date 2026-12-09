//
//  XHCIPreInit.cpp
//  XHCIPreInit
//
//  For each AMD xHCI controller (1022:1639) this runs once, at match time,
//  before AppleUSBXHCIPCI:
//    1. firmware -> OS ownership handoff (USB Legacy Support capability)
//       and USB SMIs off, the same way Linux does it
//    2. halt the controller (stops any transfer the firmware left running)
//    3. switch PCI bus mastering off, so the controller cannot write to
//       memory macOS now owns (the hardware effect of GUX-RyzenXHCIFix)
//    4. reset it (HCRST) and wait until it reports ready (CNR clear)
//    5. clear leftover status bits on the controller and on every port
//    6. return nullptr from probe(), so Apple's driver attaches normally;
//       it turns bus mastering back on itself
//
//  Boot-args:
//    -xhcipreoff       do nothing at all
//    -xhcipreguxonly   only what GUX-RyzenXHCIFix does to the hardware:
//                      PCI command register = memory space only
//
//  Results are published on the controller's PCI node in ioreg as the
//  "XHCIPreInit" dictionary.
//

#include "XHCIPreInit.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSBoolean.h>
#include <pexpert/pexpert.h>

#define super IOService
OSDefineMetaClassAndStructors(XHCIPreInit, IOService)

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

static void putNum(OSDictionary *d, const char *key, uint64_t val, uint32_t bits = 32) {
    OSNumber *n = OSNumber::withNumber(val, bits);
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

// ---------------------------------------------------------------------------
// probe
// ---------------------------------------------------------------------------

IOService *XHCIPreInit::probe(IOService *provider, SInt32 *score) {
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci)
        return nullptr;

    OSDictionary *res = OSDictionary::withCapacity(24);
    if (!res)
        return nullptr;

    putStr(res, "Version", "1.1.0");

    char arg[8];
    bool guxOnly = PE_parse_boot_argn("-xhcipreguxonly", arg, sizeof(arg));
    putStr(res, "Mode", guxOnly ? "gux-only" : "full");

    if (PE_parse_boot_argn("-xhcipreoff", arg, sizeof(arg))) {
        putStr(res, "Result", "skipped (-xhcipreoff)");
        pci->setProperty("XHCIPreInit", res);
        res->release();
        return nullptr;
    }

    // Only touch real AMD xHCI functions (personality already limits this).
    UInt16 vendor = pci->configRead16(kIOPCIConfigVendorID);
    UInt16 device = pci->configRead16(kIOPCIConfigDeviceID);
    putNum(res, "PCI ID", (static_cast<uint32_t>(device) << 16) | vendor);
    if (vendor != 0x1022) {
        putStr(res, "Result", "skipped (not AMD)");
        pci->setProperty("XHCIPreInit", res);
        res->release();
        return nullptr;
    }

    UInt16 pciCmdBefore = pci->configRead16(kIOPCIConfigCommand);
    putNum(res, "PCI COMMAND before", pciCmdBefore, 16);
    putBool(res, "Bus master before", (pciCmdBefore & kIOPCICommandBusMaster) != 0);

    if (guxOnly) {
        // Exactly what GenericUSBXHCI's UIMInitialize writes before the
        // fork makes it bail out. Nothing else of GUX touches the hardware.
        pci->configWrite16(kIOPCIConfigCommand, kIOPCICommandMemorySpace);
        putNum(res, "PCI COMMAND after", pci->configRead16(kIOPCIConfigCommand), 16);
        putStr(res, "Result", "done (gux-only)");
        pci->setProperty("XHCIPreInit", res);
        res->release();
        return nullptr;
    }

    pci->setMemoryEnable(true);

    IOMemoryMap *map = pci->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
    if (!map) {
        putStr(res, "Result", "failed (cannot map BAR0)");
        pci->setProperty("XHCIPreInit", res);
        res->release();
        return nullptr;
    }

    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    uint64_t barLen = map->getLength();

    uint32_t cap0 = rd32(base, kCapLength);
    if (cap0 == 0xFFFFFFFFu) {
        putStr(res, "Result", "failed (registers read all ones)");
        pci->setProperty("XHCIPreInit", res);
        res->release();
        map->release();
        return nullptr;
    }

    uint32_t capLen   = cap0 & 0xFF;
    uint32_t maxPorts = (rd32(base, kHcsParams1) >> 24) & 0xFF;
    uint32_t xecp     = ((rd32(base, kHccParams1) >> 16) & 0xFFFF) << 2;
    volatile uint8_t *op = base + capLen;

    putNum(res, "MaxPorts", maxPorts, 8);

    // --- 1. firmware -> OS handoff, SMIs off -------------------------------
    bool legacyFound = false;
    uint32_t off = xecp;
    for (int guard = 0; off != 0 && off + 8 <= barLen && guard < 64; guard++) {
        uint32_t v = rd32(base, off);
        if (v == 0xFFFFFFFFu)
            break;
        if ((v & 0xFF) == kExtCapLegacy) {
            legacyFound = true;
            bool biosOwned = (v & kLegBiosOwned) != 0;
            putBool(res, "Legacy BIOS owned before", biosOwned);

            bool handoffOk = true;
            uint32_t t = 0;
            if (biosOwned) {
                wr32(base, off, v | kLegOsOwned);
                handoffOk = waitFor(base, off, kLegBiosOwned, 0, kHandoffTimeout, &t);
                if (!handoffOk) {
                    // Firmware did not let go: take it anyway, like Linux.
                    uint32_t cur = rd32(base, off);
                    wr32(base, off, (cur & ~kLegBiosOwned) | kLegOsOwned);
                }
            }
            putBool(res, "Legacy handoff OK", handoffOk);
            putNum(res, "Legacy handoff us", t);

            uint32_t ctl = rd32(base, off + 4);
            putNum(res, "Legacy CTLSTS before", ctl);
            wr32(base, off + 4, (ctl & kLegCtlKeep) | kLegCtlEvents);
            putNum(res, "Legacy CTLSTS after", rd32(base, off + 4));
            break;
        }
        uint32_t next = (v >> 8) & 0xFF;
        if (next == 0)
            break;
        off += next << 2;
    }
    putBool(res, "Legacy capability found", legacyFound);

    // --- 2. halt ------------------------------------------------------------
    uint32_t cmd = rd32(op, kUsbCmd);
    uint32_t sts = rd32(op, kUsbSts);
    putNum(res, "USBCMD before", cmd);
    putNum(res, "USBSTS before", sts);
    // Key diagnostic: was the firmware's USB driver still running the
    // controller (and so still doing DMA) when macOS took over?
    putBool(res, "Was running", (cmd & kCmdRun) != 0);

    bool halted = (sts & kStsHalted) != 0;
    uint32_t haltUs = 0;
    if (!halted) {
        wr32(op, kUsbCmd, cmd & ~kCmdRun);
        halted = waitFor(op, kUsbSts, kStsHalted, kStsHalted, kHaltTimeout, &haltUs);
    }
    putBool(res, "Halted", halted);
    putNum(res, "Halt us", haltUs);

    // --- 3. bus mastering off -------------------------------------------------
    // Done after the halt so the controller could finish cleanly, and even
    // if the halt timed out, so DMA stops either way. Other bits are kept;
    // memory space stays on for the register accesses below.
    UInt16 pciCmd = pci->configRead16(kIOPCIConfigCommand);
    pci->configWrite16(kIOPCIConfigCommand,
                       static_cast<UInt16>((pciCmd & ~kIOPCICommandBusMaster) | kIOPCICommandMemorySpace));
    putNum(res, "PCI COMMAND after", pci->configRead16(kIOPCIConfigCommand), 16);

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
    putNum(res, "Reset us", resetUs + 2000);
    putNum(res, "Ready us", readyUs);

    // --- 5. clear leftover status ------------------------------------------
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
    putNum(res, "Ports with changes cleared", portsCleared, 8);

    putNum(res, "USBCMD after", rd32(op, kUsbCmd));
    putNum(res, "USBSTS after", rd32(op, kUsbSts));
    putStr(res, "Result", resetOk ? "done" : (halted ? "reset timed out" : "halt timed out"));

    pci->setProperty("XHCIPreInit", res);
    res->release();
    map->release();

    // Step aside: AppleUSBXHCIPCI is the next candidate.
    return nullptr;
}
