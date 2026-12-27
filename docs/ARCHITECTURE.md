# Architecture

How the RTL8188EE kext is put together, and how a frame or a command moves
through it. Function names are the real ones in the tree. Section numbers
(§N) point into [findings.md](findings.md), which holds the evidence and
history behind each decision.

## 1. The three layers

```
 macOS network stack (IONetworkingFamily)          tools/ctl_rtl8188ee (userspace)
        │  outputPacket / inputPacket                     │ IOConnectCall*
        ▼                                                 ▼
┌──────────────────────── src/macos/  (C++, IOKit) ────────────────────────┐
│ RTL8188EEPCIDevice : IOEthernetController   RTL8188EEUserClient          │
│   PCI, BAR2 MMIO, IRQ, DMA, netif, TX flow     selectors 0–9 → cmd*()    │
│ RTL8188EEIEEE80211 : OSObject                                            │
│   our own 802.11 station MLME: scan, auth, assoc, WPA2-PSK 4-way,        │
│   ADDBA/BlockAck, RX A-MPDU reorder, 802.11 <-> Ethernet conversion      │
└───────┬──────────────────────────────────────────────────▲───────────────┘
        │ calls rtl_pci_probe(), hw->ops->{start,tx,…},     │ rtlwifi_hw_callbacks
        │ rtlwifi_*() bridge functions                      │ (rx_frame, tx_status, scan_done)
┌───────▼──────────────── src/compat/  (C, -mkernel) ──────┴───────────────┐
│ rtlwifi_compat.h  (force-included into every driver .c via -include)     │
│ linux/*.h net/*.h  stand-ins for Linux kernel + mac80211/cfg80211 APIs   │
│ rtlwifi_compat.c   mac80211 entry points the driver calls, timers and    │
│                    workqueues on thread_call, ISR + RX-ring drain,       │
│                    TX-complete, logging, kext start/stop entry           │
│ rtl8188ee_firmware.c + fw_blobs_rtl8188ee.c   embedded firmware          │
└───────┬──────────────────────────────────────────────────────────────────┘
        │ same symbols the Linux kernel would provide
┌───────▼──────────────── src/rtlwifi/ (vendored upstream Linux, untouched) ┐
│ shared: base cam core debug efuse ps rc regd stats pci                   │
│ chip:   rtl8188ee/{dm fw hw led phy pwrseq rf sw table trx}              │
└──────────────────────────────────────────────────────────────────────────┘
                     │ MMIO via BAR2, DMA rings
                     ▼
                 RTL8188EE hardware
```

**Key design choice: mac80211 is bypassed.** Upstream rtlwifi expects to sit
under Linux mac80211, which does the MLME, encapsulation, and
key handling. Here, `RTL8188EEIEEE80211` does that work itself and calls the
driver's `ieee80211_ops` (`hw->ops->tx`, `->start`, `->add_interface`,
`->set_key`, `->bss_info_changed`, …) directly. The compat layer gives the
driver the mac80211 *functions it calls back* (`ieee80211_rx_irqsafe`,
`ieee80211_tx_status_irqsafe`, `ieee80211_scan_completed`,
`ieee80211_find_sta`, …), routed to C++ through `rtlwifi_hw_callbacks`.
Many mac80211 entry points are deliberate no-ops; see the comments next to
each in `rtlwifi_compat.c`.

## 2. Build composition

`Makefile.rtl8188ee` compiles four groups into one Mach-O kext binary:

| Group | Sources | Flags | Notes |
|---|---|---|---|
| Driver | `src/rtlwifi/*.c` (9 core + `pci.c`), `src/rtlwifi/rtl8188ee/*.c` (10) | `DRIVER_CFLAGS` | `-include rtlwifi_compat.h`, `-D__KERNEL__ -DRTL8188EE_MACOS`, many `-Wno-*` |
| Compat | `src/compat/rtlwifi_compat.c` | `DRIVER_CFLAGS` | Sees real `wifi.h` and rtlwifi's `pci.h` |
| Firmware | `rtl8188ee_firmware.c`, `fw_blobs_rtl8188ee.c` (generated) | `FW_CFLAGS` | Built **without** Linux shims, so no type clashes |
| Wrapper | `src/macos/*.cpp`, `kmod_info.c` | `KEXT_CXXFLAGS` (C++17, `-fapple-kext`) | Includes compat headers inside `extern "C"` |

Linked `-static -nostdlib -Xlinker -kext` against MacKernelSDK's
`libkmod.a`/`libkmodc++.a`. Bundle skeleton (Info.plist) is rsynced from
`src/macos/rtl8188ee.kext/`.

Include search order for driver files is **`src/rtlwifi` → `src/rtlwifi/rtl8188ee` →
`src/compat` → `src/compat/linux` → `src/compat/net` → `src/macos`**. The
real rtlwifi headers must win on the `pci.h`/`usb.h` name collision (§87).

## 3. Load and startup sequence

1. `kmod_info.c` declares the kmod (`com.rtlwifi.rtl8188ee`). Its start/stop
   (`rtl8188ee_module_start/_stop` in `rtlwifi_compat.c`) just return success.
2. IOKit matches the Info.plist personality (`IOPCIMatch 0x817910EC`,
   `IOClass RTL8188EEPCIDevice`, probe score 5000). `RTL8188EEKext` is
   compiled in but is **not** used by any personality.
3. `RTL8188EEPCIDevice::start()`:
   1. Enable bus mastering and memory space, map **BAR2**
      (`kIOPCIConfigBaseAddress2`; rtlwifi uses `bar_id = 2` for this chip, §40.11).
   2. Publish global compat ops (`rtl8188ee_pci_io_ops`, `rtl8188ee_dma_ops`)
      pointing at static `compat_*` functions that call back into this object.
      **There is one global device instance** (`g_pci_dev_instance`).
   3. `rtlwifi_compat_init()`. Build a fake `struct pci_dev`
      (vendor/device, `resource[2]` = BAR2 VA, a non-NULL `bus`, §95.4).
   4. Create work loop, command gate, `IOInterruptEventSource` (still
      disabled).
   5. `RTL8188EEIEEE80211::create()` → `init()` registers
      `rtlwifi_hw_callbacks` and creates its own work loop, timer, and
      thread_calls. The reorder timer goes on the **PCI device's** work loop.
   6. `rtlwifi_force_wifi_only()` (documented no-op for this chip).
   7. `RTL8188EEIEEE80211::start()`:
      - `rtl_pci_probe(pdev, &fake_id)` with `driver_data = &rtl88ee_hal_cfg`.
        This runs the real Linux probe: `ieee80211_alloc_hw` (compat; records
        the global hw), EFUSE read, firmware request (embedded blob),
        `ieee80211_register_hw`.
      - `rtlwifi_get_hw()` → `_hw`, then `_rtwdev = _hw->priv` (a `struct rtl_priv *`).
      - `rtlwifi_mark_interface_started()`. Without this, `rtl_op_start()`
        returns 0 without starting the adapter and interrupts are never
        enabled (§96 follow-up).
      - MAC from `_hw->wiphy->perm_addr`. Allocate a STA `ieee80211_vif`,
        `hw->ops->add_interface`, `rtlwifi_register_vif`.
      - `hw->ops->start()` → `rtl_pci_start` → hardware init, firmware
        download, `enable_interrupt`.
   8. `attachDevice()` creates the `IOEthernetInterface` (MAC now known),
      media, and gated output queue. Then the TX-resume callback is set, the
      IRQ source enabled, a 1 s debug timer started, and `registerService()`
      publishes the service for the CLI.
4. `enable()` (interface up) → `powerOn()` (idempotent `hw->ops->start`),
   start the TX queue. `disable()` reverses it.

Teardown (`stop()` → `teardown()`) runs these steps in reverse order and
ends in `rtl_pci_disconnect()`.

## 4. Interrupt and RX path

```
IOInterruptEventSource (PCI dev work loop)
 └ RTL8188EEPCIDevice::handleInterrupt
    └ RTL8188EEIEEE80211::handleInterrupt
       └ rtlwifi_do_interrupt()                         [rtlwifi_compat.c]
          ├ cfg->ops->disable_interrupt / interrupt_recognized   (read+clear ISR)
          ├ BEDOK → rtlwifi_pci_tx_isr(BE_QUEUE)  → free skbs, wake queue
          │                                          → tx-resume cb → resumeTxIfStalled
          ├ ROK|RDU → drain RX MPDU ring:
          │    own bit set? stop
          │    dma_sync_single_for_cpu  (bounce → skb->data, §108)
          │    dma_unmap_single
          │    query_rx_desc, skb_put/skb_reserve
          │    filter C2H packets (§107)
          │    ieee80211_rx_irqsafe(hw, skb)   → stats.rxbytesunicast += len
          │       └ g_hw_cbs->rx_frame → RTL8188EEIEEE80211::rxFrame
          │    re-arm descriptor with new skb, or old skb if alloc failed (§116)
          └ cfg->ops->enable_interrupt
```

This is a port of upstream `_rtl_pci_interrupt()` and the descriptor branch
of `_rtl_pci_rx_interrupt()` (`pci.c`). Only the BE TX queue's completion is
handled.

`RTL8188EEIEEE80211::rxFrame()` dispatches on the frame type:

- **Management** → `processRxMgmt()`: beacons and probe responses
  (`processScanResult` → BSS list; `rtl_beacon_statistic` feeds the link
  watchdog), auth, assoc response (`processAssocResponse`), deauth/disassoc,
  BlockAck action frames (`handleBackAction`).
- **Data** → `processRxData()`. Drops the frame unless connected or
  handshaking. Calls `rtlwifi_mark_rx_activity()` (keeps upstream's 10 s
  "AP off" watchdog satisfied, §109/§110). QoS frames on a TID with an
  active RX BlockAck go to `rxReorderInput()`, which holds them in a 64-slot
  window until in order, or until the 60 ms `reorderTimer` flushes them.
  Everything else goes to `deliverDataFrame()`.
- `deliverDataFrame()` strips the 802.11 header and CCMP IV. EAPOL frames go
  to `handleEAPOL()`. A-MSDU is split by `deAmsdu()`. Ethernet frames go
  through `deliverEthernet()` → `RTL8188EEPCIDevice::injectRxFrame()` →
  `IONetworkInterface::inputPacket`.

Decryption is done by the hardware CAM, using keys installed via
`hw->ops->set_key` in `installKey()`.

## 5. TX path

```
macOS stack → IOGatedOutputQueue (256 entries, PCI dev work loop)
 └ RTL8188EEPCIDevice::outputPacket
    ├ drop if !_enabled                         ([txdropdiag])
    ├ rtlwifi_be_tx_avail() < 96 → _txStalled, return kIOReturnOutputStall
    └ RTL8188EEIEEE80211::outputPacket → txDataFrame
         Ethernet → 802.11 (QoS) data, ToDS, LLC/SNAP, CCMP header if WPA2,
         per-TID sequence number, A-MPDU flag if a TX BA is active
         → _hw->ops->tx(hw, &ctrl, skb)  (rtl_op_tx → rtl_pci_tx → BE ring)
         → rtlwifi_add_tx_bytes()
TX complete IRQ → rtlwifi_pci_tx_isr → ieee80211_wake_queue
   → tx-resume cb → resumeTxIfStalled() when avail ≥ 160 → queue->service()
```

The 1 s debug timer also calls `resumeTxIfStalled()` as a safety net.
Management and control frames use `txMgmtFrame()` / `txNullFunc()` /
`txProbeRequest()` and also call `hw->ops->tx` directly.

## 6. Station state machine (RTL8188EEIEEE80211)

States: `IDLE → SCANNING → AUTHENTICATING → ASSOCIATING → HANDSHAKING → CONNECTED`
(and `DISCONNECTING`). A scan started while connected records
`_scanReturnState = CONNECTED` and returns there afterwards.

| Step | Code | Notes |
|---|---|---|
| Scan | `cmdScan()` | Uses `hw->ops->hw_scan` if `rtlwifi_hw_scan_supported()`. Otherwise `runManualScan()` on a thread_call: per-channel `rtlwifi_sw_scan_*` + probe requests (the normal path for this chip). |
| Connect | `cmdConnect(ssid, pw)` → `connectTCFn` thread_call → `doAuthenticate()` | Picks the BSS from the scan list, sets channel/BSSID via `rtlwifi_connect_hw_setup()`, sends open-system auth |
| Assoc | `doAssociate()` / `buildAssocReq()` / `processAssocResponse()` | Builds the RSN IE (CCMP-PSK selection), HT caps. On success: STA alloc, `rtlwifi_set_vif_sta`, `bss_info_changed` |
| 4-way | `handleEAPOL()` / `deriveKeys()` / `sendEAPOLKey()` | In-kext PBKDF2/HMAC-SHA1 PMK/PTK, AES key unwrap for the GTK. All crypto is in `RTL8188EEIEEE80211.cpp` |
| Keys | `installKey()` | `hw->ops->set_key` for PTK and GTK |
| BA | `startTxAggregation()`, `sendAddbaRequest/Response()`, `rxBaSetup/Teardown()` | Our MLME negotiates ADDBA. The hardware sends the BlockAck |
| Timeouts | `_timer` → `onTimer()` | Retries/timeouts per state on the IEEE80211 work loop |
| Disconnect | `cmdDisconnect()` → `doDisconnect()` | Deauth, clear keys, release STA, tear down BA |

The upstream rtlwifi watchdog (`rtl_watchdog_wq_callback`) still runs via
compat workqueues. It can declare "AP off" if both its beacon and RX
counters stay at zero for 10 s, which is why the two bridge calls above
exist.

## 7. Concurrency model

| Context | What runs there |
|---|---|
| PCI device `_workLoop` | IRQ bottom half (`rtlwifi_do_interrupt`: RX drain, TX completion), gated output queue (`outputPacket`), RX reorder timer, 1 s debug timer |
| IEEE80211 `_wl` | State-machine timer (`onTimer`), command gate |
| thread_calls | `connectTCFn` (auth start), `manualScanTCFn` (manual scan), every Linux `timer_list`/`work_struct`/`delayed_work` (compat, `rtlwifi_compat.c` ~L1200–1600) |
| User-client threads | `cmd*()` entry points |

RX delivery must stay on the single PCI work loop. `injectRxFrame()` is not
re-entrant, which is why the reorder timer lives there. `_rxBaLock` guards the
reorder buffers. `_bssLock` guards the scan list. Upstream's `irq_th_lock` is
intentionally omitted in the ISR port, because the event source serializes
it (§115.1 explains why adding the lock back was wrong).

## 8. DMA

`dma_alloc_coherent` → `RTL8188EEPCIDevice::allocCoherent()`
(`IOBufferMemoryDescriptor`, physically contiguous, tracked in `_dmaList`).

`dma_map_single` is implemented with **bounce buffers**: a separate
contiguous buffer is allocated, and its physical address is given to the
hardware. The original VA is remembered via `setBounceOrigVA`.
`dma_sync_single_for_cpu` copies bounce → original (`syncBounceForCpu`).
Unmap frees the entry. Frees requested while preemption is disabled (TX ISR)
are deferred to `_dmaPendingFree` and drained later (`drainPendingFree()`
from `outputPacket` and teardown).

## 9. Firmware

`firmware/rtl8188efw.bin` → `tools/gen_fw_blobs_rtl8188ee.py` →
`src/compat/fw_blobs_rtl8188ee.c` (zlib-compressed byte arrays,
`rtl8188ee_fw_blobs[]`). The driver's `request_firmware_nowait()` /
`request_firmware()` (compat `linux/firmware.h`) resolve to
`rtl8188ee_*` functions in `rtl8188ee_firmware.c`. Those inflate the blob
and invoke the callback **synchronously**. `rtl8188ee_find_fw_dir()` is a
no-op left over from file-based loading.

## 10. User-client ABI

Service: `IOServiceMatching("RTL8188EEPCIDevice")`. Selectors
(`RTL8188EEUserClient.hpp`, mirrored in `tools/ctl_rtl8188ee.c`):

| # | Selector | I/O | CLI |
|---|---|---|---|
| 0 | Scan | – | `scan` |
| 1 | Connect | in: `RTL8188EEConnectArgs {ssid[33], password[64]}` | `connect` |
| 2 | Disconnect | – | `disconnect` |
| 3 | GetState | out: `RTL8188EEStateResult` | `state` |
| 4 | GetBSSList | out: packed bytes (see `cmd_bsslist()`) | `bsslist` |
| 5 | GetRSSI | out scalar | not wired |
| 6 | SetDebug | in scalar → `rtl8188ee_log_level` | not wired |
| 7 | GetLog | out: compat ring-buffer log (`rtl8188ee_read_log`) | not wired |
| 8 | PowerOn | – | `poweron` |
| 9 | PowerOff | – | `poweroff` |

The struct layouts are shared ABI between kext and CLI. Change both sides
together.

## 11. Diagnostics

Logs go to the kernel log with the prefix `rtl8188ee:` or `rtlwifi:`.
The driver's Linux-style `printk`/`dev_*` calls go through `rtl8188ee_printk`
(`rtlwifi_compat.c`). It filters by `rtl8188ee_log_level`, mirrors each line to
`IOLog`, and also appends it to a ring buffer that the GetLog selector reads.
Temporary instrumentation is tagged and rate-limited:

| Tag | Where | Question it answers |
|---|---|---|
| `---- STAGE:` | `IEEE80211::start` | How far probe/start got |
| `[rxdiag]` / `[authrxdiag]` | `rxFrame` | Which frames arrive during scan / auth |
| `[rxdatadiag]` `[amsdudiag]` `[rxdropdiag]` | data RX path | Delivery to the stack |
| `[rxbadiag]` | `processRxData` | Frames held in the BA reorder buffer (§119, untested) |
| `[txdatadiag]` `[txstalldiag]` `[txdropdiag]` | TX path / TX ISR / `outputPacket` | Where TX stalls or drops |
| `rcr-diag:` `iqklc-diag:` | after `hw->ops->start` | RCR register / IQK calibration (both ruled out, §98/§99) |
| `BE ring:` | `rtlwifi_debug_dump_tx_state` (1 s timer when stalled) | TX ring occupancy |
