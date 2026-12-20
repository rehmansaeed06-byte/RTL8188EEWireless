# findings.md index

[findings.md](findings.md) is an ~11,000-line, append-only engineering log.
Sections are numbered (§1–§120) and **later sections often correct earlier
ones**. Use this index to jump to the relevant part. If two sections
disagree, the higher-numbered one wins.

Tip: `grep -n '^# 108\.' docs/findings.md` gives the line for a section.
Line numbers below are approximate.

## Reading notes

- The log was written while the code was still named after its parent
  project, **Feixiao** (rtw88-based). `RTW88PCIDevice`, `RTW88IEEE80211`,
  `ctl_rtw88`, and `rtw88_compat.c` refer to today's `RTL8188EE*` classes,
  `tools/ctl_rtl8188ee.c`, and `rtlwifi_compat.c`. See the table in
  [../CLAUDE.md](../CLAUDE.md).
- "The person's local `linux-kernel` checkout" and "the handover doc" are
  not in this repo. `src/rtlwifi/` is the vendored equivalent of the former.
- "CONFIRMED" means read in source or seen on hardware. "LIKELY" or
  "hypothesis" means not yet verified. "RULED OUT" means it's been tested and
  isn't the cause.

## Current state (as of §120, the last section)

| Area | Status | Where |
|---|---|---|
| Build | Clean build and link, loads on hardware | §72, §86, §95 |
| Scan / BSS list | Working | §102–§108 |
| WPA2-PSK connect | Working | §109 |
| Link survives > 20 s | Fixed (watchdog starvation) | §110 |
| TX stall under load | Fixed (TX-ISR wake-queue) | §111, §112 |
| TX-ISR kernel panic | Lock "fix" reverted, no real race | §114, §115.1–115.4 |
| RX ring slot leak under memory pressure | Fixed (re-arm with old skb) | §116 |
| **RX stall / "ping fails, traffic flows" under load** | **OPEN**. Leading theory: RX BA reorder buffer. `[rxbadiag]` added, never tested | §115.5–115.6, §119, §120 |
| Throughput ~3× below phone | **OPEN**, not investigated | §113 |

Ruled out for the open RX issue (§120): firmware LPS (off by default),
TX-ISR stuck descriptor (§117), `outputPacket` early drop (§118), and
routing/dual-interface artifacts. Not yet examined: `.inactiveps = true`.

Process notes from §115.4 and §120:
- After any rebuild, check `kextstat | grep -i rtl` and `ifconfig` before
  reproducing anything (§117: a build with no errors failed to attach
  silently).
- Don't trust an empty `dmesg -w` / `log stream` until you've seen it
  capture a known-good line.

## Topic map

### Architecture and source mapping (source reading, no code yet)
| § | Topic |
|---|---|
| 1–39 | Summary of early findings: chip is rtlwifi, not rtw88. `rtl_priv` layout. Category A/B/C audit of the Feixiao wrapper |
| 40–40.17 | rtlwifi source traces: LPS hazard, IQK trigger points, full TX path, BAR/MMIO (`bar_id=2`), `_rtl_pci_find_adapter`, `sw.c` module params, MSI/ISR, BT-coexist (none on this chip), firmware callback timing |
| 41–44 | Open-items list, next steps, **dev rules** (§43: don't touch the stable EFI, don't test unverified kexts on the stable boot config), conclusion |
| 45 | **Major correction**: Feixiao compiles unmodified upstream rtw88. The same approach is adopted for rtlwifi |
| 46–54 | IOKit driving sequence, compat API coverage diff, `rtl_pci_probe`/`rtw_register_hw` bodies, RX/TX wiring, scan flag, RX decryption status |

### Building it
| § | Topic |
|---|---|
| 55 | `rtlwifi_compat.{c,h}` skeleton. Callback signatures. CCMP IV. Duplicate-symbol problem |
| 56 | Firmware loading path, `gen_fw_blobs_rtl8188ee.py` fork |
| 57 | Separate `Makefile.rtl8188ee` resolves the duplicate symbols |
| 58 | Exact `rtlwifi-objs` list (why `pci.c` is separate, `stats.c` added) |
| 59 | Reusing the Feixiao C++ wrapper. rtlwifi has no `hw_scan` (manual scan instead) |
| 60–61 | `rtlwifi_sw_scan_*` bridges. The 9 `ieee80211_ops` signatures |
| 62 | MacKernelSDK as submodule, compat headers vendored in, repo now standalone |
| 63–75 | Build attempts 1–11, error by error. §72 is the first clean build. §72.8: real firmware embedded. §72.9: workqueues on `thread_call` |
| 76–87 | Forking the `RTW88*.cpp` wrapper. Compile-error buckets A–E taken to 0. **§87: include-order `pci.h` shadowing bug** |

### Loading it
| § | Topic |
|---|---|
| 88–94 | First `kextutil` load: 48 undefined symbols, closed in clusters (kernel primitives, `local_irq_*`/RCU, frame helpers, TX-BA no-ops) |
| 95 | VHT symbols closed, **first successful load**. NULL `pdev->bus` crash fixed (§95.4). Class rename deferred (§95.2) |

### Bring-up on hardware
| § | Topic |
|---|---|
| 96 | TX gating OK. User client works. **Interrupt storm** from the no-op ISR stub (§96.5). Real ISR scoped (§96.6) |
| 97 | ISR implemented. Real cause of "no RX ever": `RTL_STATUS_INTERFACE_START` never set → `rtlwifi_mark_interface_started()` |
| 98–99 | RCR and IQK/LC ruled out as the cause of rare RX. Chip confirmed 1T1R |
| 100–101 | `rx_byte_count` / `tx_byte_count` stuck at 0, fixed |
| 102–106 | `bsslist` wired up but empty. All frames `fc=0x0000`. Descriptor deep-dive |
| 107 | Missing C2H packet filter in the RX loop |
| **108** | **Root cause: missing `dma_sync_single_for_cpu()` on RX bounce buffers** |
| 109 | Connect timeout: `rtlphy->current_channel` never set. **First WPA2 connect** |
| 110 | "AP off" false disconnect: watchdog starved → `rtl_beacon_statistic`, `rtlwifi_mark_rx_activity` |

### Stability under load (current work)
| § | Topic |
|---|---|
| 111–112 | TX-ISR wake-queue fix confirmed. Queuing delay doesn't reproduce |
| 113 | Throughput gap (open) |
| 114–115 | TX-ISR panic. Lock fix reverted (wrong). RX goes silent under download load |
| 116 | RX re-arm alloc-failure bug fixed |
| 117–119 | `[txstalldiag]`, `[txdropdiag]`, `[rxbadiag]` instrumentation |
| 120 | Leads ruled out, process notes |

## Adding to the log

Append a new `# 121. <title>` section before the `# End of Findings` line.
Say what was observed, what source was read (upstream `file.c:line`), what
changed (file and function), and whether it was confirmed on hardware. Then
update the "Current state" table above.
