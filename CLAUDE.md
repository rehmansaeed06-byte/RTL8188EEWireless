# CLAUDE.md — agent guide for RTL8188EEWireless

A macOS kext (x86_64, macOS 11+, tested on Monterey via OpenCore) for the
Realtek **RTL8188EE** PCIe Wi-Fi chip (PCI `10EC:8179`). It compiles the
**unmodified upstream Linux `rtlwifi` driver** against a hand-written
Linux-API compatibility layer, and wraps it in an IOKit
`IOEthernetController` that runs its own 802.11 station state machine
(scan / auth / assoc / WPA2-PSK).

Project status: **paused**. It connects and passes traffic. One known open
bug: RX stalls under sustained load (see "Current open work" below).

## Read these first

| Doc | What it gives you |
|---|---|
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | Layers, startup sequence, IRQ/RX/TX paths, threading, DMA, user-client ABI |
| [docs/FINDINGS_INDEX.md](docs/FINDINGS_INDEX.md) | Topic map of the ~11k-line debugging log, plus current open items |
| [src/macos/README.md](src/macos/README.md) | The IOKit/C++ wrapper, class by class |
| [src/compat/README.md](src/compat/README.md) | The Linux-API shim layer and its rules |
| [src/rtlwifi/README.md](src/rtlwifi/README.md) | What's vendored, what's actually compiled |
| [docs/findings.md](docs/findings.md) | The full log. **Don't read it top to bottom**: use the index |

## Build

```bash
git submodule update --init          # MacKernelSDK (acidanthera), required
make -f Makefile.rtl8188ee -j8 kext  # -> build/out/rtl8188ee.kext
make -f Makefile.rtl8188ee clean     # rm -rf build/
cc tools/ctl_rtl8188ee.c -o ctl_rtl8188ee -framework IOKit -framework CoreFoundation
```

- A clean build succeeds with ~850 warnings. Nearly all come from vendored
  Linux code compiled with relaxed flags. **Warnings are not a regression
  signal; errors and new link-time undefined symbols are.**
- Apple ships GNU Make 3.81. Don't rely on newer Make features. Parallelism
  is opt-in via `-jN` (see the Makefile comment for why).
- `src/compat/fw_blobs_rtl8188ee.c` is **generated** from `firmware/*.bin`
  by `tools/gen_fw_blobs_rtl8188ee.py` (Make rule regenerates it). Don't
  hand-edit it.
- The kext is built x86_64-only (`-arch x86_64`). The target is an Intel
  Hackintosh.

## Testing reality

There is **no unit-test suite and no simulator**. The only real test is
loading the kext on a machine with the chip (Hackintosh + OpenCore,
SIP relaxed; see README). An agent can normally verify only:

1. `make -f Makefile.rtl8188ee kext` succeeds (compile + link).
2. The linked binary has no *new* undefined symbols. Diff
   `nm -u build/out/rtl8188ee.kext/Contents/MacOS/rtl8188ee` before and after
   your change (~527 today, all expected to resolve against kernel KPIs). A
   new Linux-ism such as `ieee80211_foo` or `kvfree` means a missing compat
   shim, and the kext will fail to load (findings §88–95 is that history).

State clearly in any summary that hardware behavior was **not** tested.
When the user does test on hardware, the checklist is:
`kextstat | grep -i rtl` and `ifconfig` (interface appears, e.g. `en2`)
**before** reproducing anything. A kext can build cleanly and still
silently fail to attach (findings §117: a userspace `<mach/mach_time.h>`
include did exactly this, with zero log output).

On-device control: `./ctl_rtl8188ee poweron|state|scan|bsslist|connect <ssid> <pw>|disconnect|poweroff`.
Logs: `sudo dmesg | grep -i rtl` or
`log show --last 5m --predicate 'eventMessage CONTAINS "rtl8188ee"'`. Kext
log lines are prefixed `rtl8188ee:` (wrapper) or `rtlwifi:` (compat). Before
reading silence as evidence, confirm the capture shows *some* expected line
(§115.4: both tools dropped output in past sessions).

## Directory map

```
src/rtlwifi/     vendored Linux driver. DO NOT EDIT (see below)
  *.c            shared core: base cam core debug efuse ps rc regd stats + pci.c
  rtl8188ee/     chip code: dm fw hw led phy pwrseq rf sw table trx
  rtl8192*/ rtl8723*/ rtl8821ae/ btcoexist/ usb.c   NOT compiled, upstream baggage
src/compat/      our Linux-kernel API shim (C, compiled with -mkernel)
  rtlwifi_compat.{h,c}   force-included into every driver file; mac80211 stubs,
                         timers/workqueues, ISR + RX ring drain, C<->C++ bridges
  linux/ net/            header shims replacing <linux/*.h>, <net/mac80211.h>
  iokit_shim.h           kernel-safe XNU/IOKit decls for C files
  rtl8188ee_firmware.c   embedded-firmware loader (zlib), request_firmware backend
src/macos/       our IOKit C++ wrapper
  RTL8188EEPCIDevice     IOEthernetController: PCI/BAR/IRQ/DMA, macOS netif
  RTL8188EEIEEE80211     802.11 MLME: scan, auth/assoc, WPA2 4-way, BA, RX reorder
  RTL8188EEUserClient    IOUserClient for tools/ctl_rtl8188ee.c
  RTL8188EEKext          vestigial IOService; NOT the matched personality
  kmod_info.c            kmod identity; must match Info.plist
  rtl8188ee.kext/Contents/Info.plist   personality: IOClass=RTL8188EEPCIDevice
tools/           ctl_rtl8188ee.c (CLI), gen_fw_blobs_rtl8188ee.py
firmware/        rtl8188efw.bin
docs/            findings.md (debug log) + the docs listed above
MacKernelSDK/    git submodule, headers + libkmod
ctl_rtl8188ee    prebuilt x86_64 CLI binary; tracked in git despite the .gitignore entry
```

## Rules that matter (each was learned the hard way)

1. **Never modify `src/rtlwifi/`.** The whole design depends on it being
   real upstream code. Fix behavior in `src/compat/` (shim the Linux API)
   or `src/macos/` (wrapper). If upstream behavior must change, re-implement
   that piece in the compat layer and cite the upstream `file.c:line` it
   mirrors, the way `rtlwifi_do_interrupt()` mirrors `_rtl_pci_interrupt()`.
2. **C++ can't see rtlwifi structs.** `struct rtl_priv` etc. are only
   forward-declared on the C++ side: the `.cpp` files don't include
   rtlwifi's `wifi.h`, and are compiled with different flags. To touch
   rtlwifi internals from `src/macos/`, add a small `rtlwifi_*()` function
   in `rtlwifi_compat.c`, declare it in `rtlwifi_compat.h`, and call that.
   Examples: `rtlwifi_mark_interface_started()`,
   `rtlwifi_mark_rx_activity()`, `rtlwifi_add_tx_bytes()`.
3. **Include-path order is load-bearing.** In `DRIVER_CFLAGS`,
   `-I src/rtlwifi` comes *before* the compat dirs because `pci.h`/`usb.h`
   exist in both places (findings §87). Don't reorder. Inside compat C
   files, don't `#include "pci.h"` bare; see the comment at the top of
   `rtlwifi_compat.c`.
4. **Make rule order is load-bearing.** The `build/driver/rtl8188ee/%.o`
   pattern rule must stay above the generic `build/driver/%.o` rule.
5. **Kernel context only.** No userspace headers (`<mach/mach_time.h>`,
   `<stdio.h>`, …) in kext sources. Use the declarations in
   `iokit_shim.h` or declare the kernel signature explicitly.
6. **RX DMA uses bounce buffers.** Any code reading an RX skb after DMA must
   call `dma_sync_single_for_cpu()` before `dma_unmap_single()`
   (findings §108). Skipping this gave all-zero frames.
7. **The interrupt path is exactly**
   `RTL8188EEPCIDevice::handleInterrupt → RTL8188EEIEEE80211::handleInterrupt
   → rtlwifi_do_interrupt()`. Never route it to the old
   `rtl8188ee_trigger_interrupt()` no-op stub: that caused a 500k-IRQ storm
   (§96.5).
8. **Ring-slot rule:** on RX `dev_alloc_skb()` failure, re-arm the descriptor
   with the *old* skb (drop one frame). Never leave a slot un-armed (§116).
9. **Temporary diagnostics** are tagged `[xxxdiag]` (e.g. `[rxbadiag]`,
   `[txstalldiag]`, `rcr-diag:`) and rate-limited. Keep that convention.
   Remove them only once their question is answered and recorded in
   findings.md.
10. **Selector numbers** in `RTL8188EEUserClient.hpp` are an ABI shared with
    `tools/ctl_rtl8188ee.c`. Change both together, and append new selectors
    rather than renumbering.
11. Keep `kmod_info.c`'s bundle ID/version in sync with `Info.plist`
    (`com.rtlwifi.rtl8188ee`, `0.1.0`), or the kext is rejected at load.

## Naming drift (don't be confused)

The code was forked from **Feixiao**, an rtw88-based macOS scaffold. Many
comments and most of findings.md still say `rtw88`, `RTW88PCIDevice`,
`RTW88IEEE80211`, `ctl_rtw88`, `rtw88_compat.c`, `rtwdev`, or refer to a
local "handover" doc / `linux-kernel/` checkout that isn't in this repo.
Map them as follows:

| Old name in comments/log | Current name |
|---|---|
| `RTW88PCIDevice` / `RTW88IEEE80211` / `RTW88UserClient` | `RTL8188EEPCIDevice` / `RTL8188EEIEEE80211` / `RTL8188EEUserClient` |
| `ctl_rtw88` | `tools/ctl_rtl8188ee.c` |
| `rtw88_compat.c`, `rtw88_*()` bridges | `src/compat/rtlwifi_compat.c`, `rtlwifi_*()` |
| `_rtwdev` member | actually a `struct rtl_priv *` |
| `linux-kernel/.../rtlwifi/` | `src/rtlwifi/` |
| "handover" / `rtl8188ee_handover.txt` | not in repo (gitignored) |

Header comments saying "rtw88 chips" or "ctl/main.c" are stale. The code
is rtlwifi/RTL8188EE-only. Don't do drive-by renames of the old names in
the code. They're tied to findings.md cross-references.

## Current open work (as of findings §120)

- **RX-under-load stall / "ping fails while traffic keeps flowing."**
  Leading theory: the RX BlockAck reorder buffer
  (`RTL8188EEIEEE80211::rxReorderInput` / `rxReorderFlushStale`, 60 ms
  timeout) holding frames behind a sequence gap. The `[rxbadiag]`
  instrumentation was added but **never tested on hardware** (§119).
  Ruled out: firmware LPS, TX-ISR stuck descriptor, `outputPacket` drop,
  routing artifacts (§120). Next unexplored lead: `.inactiveps = true`.
- **Throughput ~3× below a phone on the same AP** (§113). Suspects: rate
  control / VHT rate helpers, A-MPDU TX aggregation use. Note: the chip is
  1T1R, 2.4 GHz only.
- `RTL8188EEKext` class is dead code (not referenced by Info.plist).
- CLI selectors 5–7 (`GetRSSI`, `SetDebug`, `GetLog`) exist in the kext
  but aren't wired into `ctl_rtl8188ee`.

## When you change things

- Cite upstream: when mirroring Linux behavior, comment with the upstream
  `file.c:line`/function and the findings.md section.
- Record non-trivial investigations or fixes as a new numbered section at
  the end of `docs/findings.md` (next is **§121**), and update
  `docs/FINDINGS_INDEX.md`'s "current state" block.
- Commit messages in this repo are short and plain.
