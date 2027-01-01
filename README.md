# RyzenXHCIBootFix

A small kext that fixes **random boot freezes on AMD Ryzen APU hackintoshes**.
It hands the processor's USB (xHCI) controllers over from the firmware cleanly,
just before Apple's USB driver starts them.

It is **not a USB driver**. Apple's own `AppleUSBXHCIPCI` still drives your
ports, and you still need your USB map. No Lilu needed.

## Symptoms

- macOS freezes at a **random point** in early boot, with a different last
  verbose line each time.
- Cold boots are the worst; some boots go through fine.
- It looks like a USB map problem: adding or changing a map seems to cause or
  fix it, until the same config freezes again.
- The old fix, GenericUSBXHCI (or GUX-RyzenXHCIFix), no longer loads on
  macOS 26 Tahoe.

## Cause

Ryzen APUs have two xHCI controllers built into the processor (`XHC0` and
`XHC1` in ACPI). The firmware uses them before macOS: for the keyboard in the
BIOS and OpenCore, and for legacy USB emulation through SMM. The xHCI spec has
the operating system ask the firmware to hand each controller over (the *USB
Legacy Support* capability), then stop and reset it before use.

At the moment macOS took over, a controller was sometimes still flagged as
**owned by the firmware** — sometimes `XHC0`, sometimes `XHC1`, different from
boot to boot. That happened even with OpenCore's `ReleaseUsbOwnership` quirk
enabled. When Apple's driver starts a controller in that state, the boot can
hang.

Because the state differs per boot, the freeze looks random. It also explains
why USB maps seemed to matter: they change timing, not the cause.

We can't see inside Apple's driver, so this is the most likely explanation
rather than a proven one. Closing exactly this window made the freezes stop.

`ReleaseUsbOwnership` can also leave a controller with **no owner at all**: it
clears the firmware's and the operating system's ownership bits when it is
done. Nothing then marks the controller as belonging to macOS. Since 1.3.0 this
kext claims it in that case too (see *Known issues*).

## What it does

For each matching controller, once, before `AppleUSBXHCIPCI` attaches:

1. Claims the controller for macOS (USB Legacy Support handoff) and turns the
   firmware's USB SMIs off. It does this even if the firmware doesn't hold the
   controller. If the firmware doesn't let go within 1 s, it takes ownership
   anyway.
2. Halts the controller, stopping anything still running.
3. Switches PCI bus mastering off, so the controller can't write to memory
   macOS now owns.
4. Resets the controller (HCRST) and waits until it reports ready.
5. Clears leftover status bits on the controller and on every port.
6. Checks that macOS still owns the controller, claims it again if not, and
   makes sure the SMIs are still off.
7. Steps aside. Apple's driver attaches as usual and turns bus mastering back
   on itself.

If a USB host controller driver is already attached, the kext does nothing.

It touches only the matching USB controllers. Anything that isn't an AMD
device is skipped, even if its ID is added to the list.

## Tested, and what we concluded

Tested hardware: **Huawei MateBook 16 (Ryzen 7 5800H, Cezanne, `1022:1639`)**
on **macOS Tahoe 26.7.1** with OpenCore.

Before:

- Random freezes, mostly on cold boots.
- No USB map fixed them: USBToolBox/UTBMap, a native USBMap.kext and an ACPI
  (`_UPC`) map all froze eventually, with GenericUSBXHCI on or off (it doesn't
  load on Tahoe anyway).
- "Shut down → enter BIOS setup → Ctrl+Alt+Del → boot macOS" froze almost
  every time.

After:

- No boot freeze so far in about two weeks of daily use, including that BIOS
  sequence.
- One other failure with 1.2.0: a boot where `XHC1` had no ports (see *Known
  issues*).
- No problems across sleep/wake cycles.
- Both controllers report `Result = done` and `Reset OK = Yes`.
- Several boots showed the firmware still owning a controller; the kext took
  it over.
- With the kext turned off again (`-ryzenxhcioff`), 6 to 7 boots in a row
  failed, also with the USB map disabled. With it back on, the next boot
  worked.

Conclusions:

- The USB map was never the cause. The firmware-to-macOS handover of the
  controllers was.
- The fix belongs **before** Apple's driver. Patching the map or ACPI can't
  reach it.

## Known issues

**1.2.0: a controller can come up without its driver (seen once).** After a
restart, `XHC1` had no ports, although the kext reported `done`. Apple's driver
had logged:

```
XHC1: AppleUSBXHCI::start: unable to obtain controller ownership from BIOS
```

The kext had found the controller running and not owned by the firmware. 1.2.0
claimed ownership only if the firmware held it, so it reset the controller but
never marked it as owned by macOS. 1.3.0 always claims it and checks again
after the reset. The failure is rare and its trigger isn't known, so this is
the likely fix, not a proven one.

If it ever happens, a full shutdown brings the ports back. Please open an issue
with the output of the commands under *Checking it worked*, taken **before**
you shut down.

## Supported controllers

| PCI ID | APUs | Status |
|---|---|---|
| `1022:1639` | Renoir, Lucienne, Cezanne, Barcelo (Ryzen 4000/5000/7030 mobile, 4000G/5000G desktop) | **tested** |
| `1022:15e0`, `1022:15e1` | Raven Ridge, Picasso (Ryzen 2000/3000 mobile, 2000G/3000G desktop) | same design, untested |
| `1022:15e5` | Dali, Pollock (Ryzen/Athlon 3000 low-end) | same design, untested |

Newer APUs (Rembrandt, Phoenix and later) are left out on purpose: their iGPUs
aren't supported on macOS, so they rarely run it. Desktop Ryzen CPUs without
an iGPU and chipset USB controllers aren't included either; this freeze isn't
known there.

If you test an untested ID, please open an issue with the result (see
*Checking it worked*).

## Adding your controller

1. Find the controller's ID. Any of these works:
   - **Windows:** Device Manager → *Universal Serial Bus controllers* → the
     AMD xHCI controller → Properties → Details → *Hardware Ids*:
     `PCI\VEN_1022&DEV_1639…` means `1022:1639`.
   - **Linux:** `lspci -nn | grep -i xhci`
   - **macOS:** `ioreg -rn XHC0 -d1 -w0 | grep '"device-id"'` (and the same
     for `XHC1`). `<39 16 00 00>` is little-endian, so it means `0x1639`.
2. Open `RyzenXHCIBootFix.kext/Contents/Info.plist`. Under
   `IOKitPersonalities → RyzenXHCIBootFix → IOPCIMatch`, add
   `0xDDDD1022` (your device ID followed by `1022`), separated by a space:

   ```
   0x15e01022 0x15e11022 0x15e51022 0x16391022 0xDDDD1022
   ```

3. Boot and check the result. If it works, please open an issue or a pull
   request so the ID can be added for everyone.

Only AMD controllers (vendor `1022`) are handled. Other IDs are matched but
skipped.

## Installing (OpenCore)

Add it to `Kernel → Add`. Load order doesn't matter, and it doesn't need Lilu.

| Key | Value |
|---|---|
| `BundlePath` | `RyzenXHCIBootFix.kext` |
| `ExecutablePath` | `Contents/MacOS/RyzenXHCIBootFix` |
| `PlistPath` | `Contents/Info.plist` |
| `Enabled` | `true` |

- Keep your USB map. This kext doesn't map ports.
- Don't combine it with GenericUSBXHCI. On older macOS, where GenericUSBXHCI
  still loads, it replaces Apple's driver; pick one or the other.
- Built for macOS 10.15 and later. Only tested on Tahoe.

### Safety switch

Add `-ryzenxhcioff` to `boot-args` to make the kext do nothing at all.

**On a machine that needs this kext, macOS may not boot with this set.** On the
test laptop it failed 6 to 7 times in a row. Keep a bootable USB stick ready,
so you can remove it again.

## Checking it worked

Each controller's PCI node in ioreg gets a `RyzenXHCIBootFix` dictionary:

```
ioreg -lw0 -r -n XHC0 -d 1 | grep -A1 RyzenXHCIBootFix
ioreg -lw0 -r -n XHC1 -d 1 | grep -A1 RyzenXHCIBootFix
```

- `Result` should be `done`, and `OS owns it` should be `Yes`.
- `Owner before` is who held the controller when macOS took over: `BIOS`,
  `none` (released by OpenCore), `OS` or `both`.
- `Was running` is read before the handover. `Yes` is normal when `Owner
  before` is `BIOS`. `Yes` with `none` is the case that failed in 1.2.0.
- `Ownership lost in reset = Yes` means the firmware took it back during the
  reset and the kext claimed it again.
- `Runs` counts how often the kext ran on this controller since boot. If it's
  more than 1, the first report is kept under `First run`.

If a controller has no ports, also check Apple's driver:

```
log show --last boot --predicate 'process == "kernel" AND eventMessage CONTAINS "AppleUSBXHCI::start"'
```

## Building

GitHub Actions builds it on every push (`.github/workflows/build.yml`, runner
`macos-26-intel`). The kext is in the run's `RyzenXHCIBootFix` artifact.

Locally:

```
git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git
make
```

## Changelog

- **1.3.0**: Always claims ownership, also when nobody holds the controller,
  and checks it again after the reset. Leaves controllers alone if a driver is
  already attached. The report now has the raw ownership registers, a run
  counter, timestamps and the first run; registers are shown in hex.
- **1.2.0**: Renamed from XHCIPreInit. Added Raven Ridge/Picasso and
  Dali/Pollock IDs. Removed the comparison test mode; the safety switch is
  now `-ryzenxhcioff`.
- **1.1.0**: First working version (as XHCIPreInit).

## Credits

- The idea came from RattletraPM's
  [GUX-RyzenXHCIFix](https://github.com/RattletraPM/GUX-RyzenXHCIFix), a
  GenericUSBXHCI fork (GenericUSBXHCI by Zenith432). It showed that touching
  the controllers before Apple's driver avoids the hang. None of its code is
  used here.
- The handoff, halt and reset follow the xHCI specification (rev. 1.2). The
  register masks match what the Linux xHCI driver uses; no code was copied.
- Written with help from Claude (Anthropic).

## License

MIT. See [LICENSE](LICENSE).
