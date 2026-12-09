# XHCIPreInit

A tiny kext for AMD Renoir/Cezanne laptops (tested target: Huawei MateBook 16,
Ryzen 7 5800H) whose macOS boot randomly freezes while the two xHCI USB
controllers (XHC0/XHC1, PCI `1022:1639`) start up.

The idea comes from
[GUX-RyzenXHCIFix](https://github.com/RattletraPM/GUX-RyzenXHCIFix): a short
GenericUSBXHCI start that exits early avoids the hang, but neither GUX nor the
fork loads on macOS Tahoe. XHCIPreInit does the same kind of early work on its
own and then steps aside.

## What it does

For each matching controller, once, before Apple's `AppleUSBXHCIPCI` attaches:

1. Firmware-to-OS ownership handoff (xHCI USB Legacy Support capability) and
   USB SMIs off, the same way Linux does it.
2. Halts the controller, stopping anything the firmware left running.
3. Switches PCI bus mastering off, so the controller can no longer write to
   memory macOS now owns. This is the only lasting hardware change the GUX
   fork makes before it bails out (its `UIMInitialize` writes the PCI command
   register as "memory space only").
4. Resets it (HCRST) and waits until it reports ready.
5. Clears leftover status bits on the controller and every port.
6. Returns nothing from `probe()`, so `AppleUSBXHCIPCI` attaches as usual and
   turns bus mastering back on itself.

It touches only the two USB controllers.

Boot-args:

- `-xhcipreoff`: do nothing.
- `-xhcipreguxonly`: only what GUX-RyzenXHCIFix does to the hardware (PCI
  command register = memory space only), for comparison.

## Checking it worked

Each controller's PCI node in ioreg gets an `XHCIPreInit` dictionary:

```
ioreg -lw0 -r -n XHC0 -d 1 | grep -A1 XHCIPreInit
ioreg -lw0 -r -n XHC1 -d 1 | grep -A1 XHCIPreInit
```

`Result` should be `done`, `Reset OK` should be `Yes`. `Was running` = `Yes`
means the firmware left that controller running (and doing DMA) when macOS
took over.

## Building

GitHub Actions builds it on push (`.github/workflows/build.yml`, runner
`macos-26-intel`); the kext is in the run's `XHCIPreInit` artifact.

Locally: `git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git`
next to the Makefile, then `make`.

## OpenCore

Add `XHCIPreInit.kext` to `Kernel -> Add` (no Lilu needed).
`ExecutablePath`: `Contents/MacOS/XHCIPreInit`.

Written with help from Claude (Anthropic).
