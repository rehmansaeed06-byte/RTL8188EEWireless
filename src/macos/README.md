# src/macos: IOKit wrapper (C++)

The macOS side of the kext. This code owns the PCI device, presents an
Ethernet interface to macOS, and runs its own 802.11 station state machine,
because mac80211 doesn't exist on macOS. It drives the compiled-in Linux
driver through `rtl_pci_probe()`, `hw->ops->*`, and the `rtlwifi_*()` bridge
functions in `src/compat/`.

Full flow diagrams: [../../docs/ARCHITECTURE.md](../../docs/ARCHITECTURE.md).

## Files

| File | Lines | Role |
|---|---|---|
| `RTL8188EEPCIDevice.{hpp,cpp}` | ~1.2k | `IOEthernetController` subclass. **The IOKit personality** (`IOClass` in Info.plist). PCI enable, BAR2 map, work loop, interrupt source, `IOGatedOutputQueue` + TX flow control (stall below 96 free BE slots, resume at 160 or more), DMA coherent/bounce allocator used by the compat DMA API, PCI config accessors, RX injection into the network stack, `newUserClient` |
| `RTL8188EEIEEE80211.{hpp,cpp}` | ~3.8k | `OSObject` that owns `ieee80211_hw`/`vif`/`sta`. Probe/start/stop. Scan (manual, per-channel). Open auth, association with RSN/HT IEs. WPA2-PSK 4-way handshake with in-file SHA1/HMAC/PBKDF2/AES-unwrap. Key install. ADDBA/BlockAck. RX A-MPDU reorder buffer. A-MSDU split. 802.11↔Ethernet conversion. Connection-state timer |
| `RTL8188EEUserClient.{hpp,cpp}` | ~360 | `IOUserClient` with selectors 0–9 (scan, connect, disconnect, state, bsslist, rssi, debug level, log, power on/off) for `tools/ctl_rtl8188ee.c` |
| `RTL8188EEKext.{hpp,cpp}` | ~60 | Plain `IOService`. **Unused**: no personality references it. Left over from the Feixiao fork |
| `kmod_info.c` | 17 | `KMOD_EXPLICIT_DECL(com.rtlwifi.rtl8188ee, "0.1.0", …)`. Must match Info.plist |
| `rtl8188ee.kext/Contents/Info.plist` | | Bundle skeleton: matches `IOPCIMatch 0x817910EC`, `OSBundleLibraries` (KPIs 21.6 = Monterey) |

## Where to look for…

| Task | Start at |
|---|---|
| Probe/bring-up failure | `RTL8188EEPCIDevice::start`, `RTL8188EEIEEE80211::start` (look for `---- STAGE:` logs) |
| Interrupts / RX ring | `RTL8188EEPCIDevice::handleInterrupt` → `rtlwifi_do_interrupt` in `src/compat/rtlwifi_compat.c` |
| Frames not reaching macOS | `rxFrame` → `processRxData` → `rxReorderInput` / `deliverDataFrame` → `deliverEthernet` → `injectRxFrame` |
| TX drops or stalls | `RTL8188EEPCIDevice::outputPacket`, `resumeTxIfStalled`, `RTL8188EEIEEE80211::txDataFrame` |
| Scan results | `cmdScan`, `runManualScan`, `processScanResult`, `cmdGetBSSList` |
| Connect failures | `cmdConnect` → `doAuthenticate` → `doAssociate` → `processAssocResponse` → `handleEAPOL`, plus `onTimer` for timeouts |
| Unexpected disconnects | `processRxMgmt` (deauth/disassoc), `doDisconnect`, and the upstream watchdog fed by `rtl_beacon_statistic` / `rtlwifi_mark_rx_activity` |
| Throughput | `htAllowed`, `startTxAggregation`, `sendAddbaRequest`, `handleBackAction`, and TX rate flags in `txDataFrame` |

## Conventions and gotchas

- Compat headers are included inside `extern "C" { … }`. The `.cpp` files
  never include rtlwifi's `wifi.h`, so `struct rtl_priv` is opaque here.
  Use a `rtlwifi_*()` bridge function (rule 2 in [CLAUDE.md](../../CLAUDE.md)).
- The member named `_rtwdev` is a `struct rtl_priv *`. The name dates from
  rtw88.
- RX frame delivery, the reorder timer, and the output queue all run on
  `RTL8188EEPCIDevice::_workLoop` (`getRxWorkLoop()`). Keep it that way:
  `injectRxFrame` isn't safe against concurrent callers.
- Blocking work started from a user-client call (connect, manual scan) runs
  on a `thread_call`, not on the caller's thread.
- Log with `IOLog("rtl8188ee: …")`. Temporary diagnostics use a `[tagdiag]`
  marker and a 1/s rate limit based on `mach_absolute_time()`, which is
  declared explicitly at the top of each file. Never include
  `<mach/mach_time.h>`.
- Many comments are stamped with dates and findings.md section numbers.
  These comments are the project's design rationale. Keep them when
  refactoring, and add your own in the same style.
