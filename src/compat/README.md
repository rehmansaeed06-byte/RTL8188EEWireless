# src/compat: Linux kernel API shim

This directory makes the unmodified Linux `rtlwifi` driver compile and run
inside an XNU kext. Everything here is our own code. Bugs fixed here instead
of in `src/rtlwifi/` keep the vendored driver identical to upstream.

See [../../docs/ARCHITECTURE.md](../../docs/ARCHITECTURE.md) for how the
pieces fit together at runtime.

## Files

| File | Role |
|---|---|
| `rtlwifi_compat.h` | Force-included (`-include`) into **every** driver `.c` and into `rtlwifi_compat.c`. Pulls in the shim headers. Declares the C↔C++ bridge API (`rtlwifi_*()`) and the callback struct `rtlwifi_hw_callbacks`. Each declaration's comment says why it exists. Read those comments before changing one |
| `rtlwifi_compat.c` | Implementations. Rough map by line: mac80211 alloc/register (`ieee80211_alloc_hw`, ~L160), RX/TX/scan callbacks into C++ (~L330–600), connect/channel helpers (~L650–750), TX ring accounting + flow-control callback (~L775–920), stats (~L940–1010), rate-control registry (~L1138), **timers and workqueues on `thread_call`** (~L1200–1600), logging ring buffer (`rtl8188ee_printk`, ~L1610–1750), kmod start/stop (~L1771), STA lookup (~L1796–1860), state bridges + temporary diagnostics (~L1867–2090), **TX ISR + main ISR / RX-ring drain** (`rtlwifi_pci_tx_isr`, `rtlwifi_do_interrupt`, ~L2091–end) |
| `linux/*.h`, `linux/mmc/*.h` | Stand-ins for `<linux/…>` headers: types, spinlock/mutex/completion → IOLock/IOSimpleLock, `sk_buff`, timers, workqueues, PCI config space, DMA API, jiffies, bitops. Mostly `static inline` wrappers or declarations implemented in `rtlwifi_compat.c` or in `RTL8188EEPCIDevice.cpp` |
| `net/mac80211.h`, `net/cfg80211.h` | The subset of mac80211/cfg80211 structs and constants rtlwifi uses (`ieee80211_hw`, `ieee80211_vif`, `ieee80211_sta`, `ieee80211_tx_info`, `ieee80211_rx_status`, frame-control helpers, `WLAN_EID_*`…). `struct ieee80211_hw` has an extra `kext_hw` field, which is the C++ context pointer |
| `iokit_shim.h` | Kernel-safe C declarations of IOKit/XNU functions (`IOMalloc`, `IOLog`, locks, `thread_call`, `mach_absolute_time`) for files compiled as plain C |
| `rtl8188ee_firmware.c` | `request_firmware*` backend. Finds the embedded blob by name, zlib-inflates it, and calls the completion callback synchronously. Compiled **without** the Linux shims |
| `fw_blobs_rtl8188ee.c` | **Generated** by `tools/gen_fw_blobs_rtl8188ee.py` from `firmware/*.bin`. Don't edit |
| `fw_blobs_rtl8188ee.h`, `rtl8188ee_fw_blobs.h` | Blob table struct. The second file is an alias include kept for the generator's naming |

## Who provides what

- **DMA, PCI config, ioremap, MSI**: the headers declare
  `rtl8188ee_dma_ops` / `rtl8188ee_pci_io_ops` function-pointer tables.
  `RTL8188EEPCIDevice::start()` fills them with `compat_*` functions that
  call into the IOKit object. Nothing works before that runs.
- **mac80211 callbacks** (`ieee80211_rx_irqsafe`, `ieee80211_tx_status*`,
  `ieee80211_scan_completed`): forwarded to the C++ object registered via
  `rtlwifi_set_hw_callbacks()`. If none is registered, the skb is freed.
- **mac80211 functions with no effect here** (`ieee80211_stop_queues`,
  TX-BA session start/stop, …): intentional no-ops, each with a comment.
  `ieee80211_wake_queue` is *not* a no-op: it fires the TX-resume callback.
- **Global state**: there's one device. `g_rtlwifi_hw` (read with
  `rtlwifi_get_hw()`), `g_rtlwifi_vif`/`g_rtlwifi_sta`, `g_hw_cbs`/`g_kext_hw`,
  and `g_tx_resume_cb` are all file-level singletons in `rtlwifi_compat.c`.
  A second card wouldn't work without refactoring them.

## Rules for editing

1. **Mirror upstream, cite it.** When you re-implement a piece of upstream
   logic (as the ISR does with `_rtl_pci_interrupt` / `_rtl_pci_rx_interrupt`),
   keep its order of operations and comment with the upstream `pci.c:line`.
   Most past bugs were small divergences from upstream (§107, §108, §116).
2. **Adding a missing Linux symbol** (an undefined symbol at link or load
   time): put a `static inline` in the matching `linux/` or `net/` header
   if it's trivial. Otherwise declare it in the header and implement it in
   `rtlwifi_compat.c`. Match the real kernel signature exactly. The driver
   may call it with `-Wno-implicit-function-declaration` in effect, so a
   wrong signature can compile silently and break at runtime.
3. **Exposing rtlwifi internals to C++**: add a `rtlwifi_<verb>()` function
   here with a plain C signature. Don't hand rtlwifi struct pointers to C++
   and expect it to dereference them.
4. **Kernel headers only.** A userspace header (e.g. `<mach/mach_time.h>`)
   once produced a kext that built cleanly but never attached (§117).
5. Don't `#include "pci.h"` from this directory: it resolves to
   `linux/pci.h`, not rtlwifi's `pci.h`. See the comment at the top of
   `rtlwifi_compat.c` for the include it uses instead.
6. Temporary diagnostics: tag with `[xxxdiag]` and rate-limit using raw
   `mach_absolute_time()` ticks. The comments mark them TEMPORARY with the
   findings section that justifies them.
