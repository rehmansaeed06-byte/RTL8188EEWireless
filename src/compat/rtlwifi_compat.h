/*
 * rtlwifi_compat.h
 *
 * Companion header for rtlwifi_compat.c. Declares the bridge-layer types
 * this compat shim needs beyond what the existing (rtw88-built)
 * src/compat/linux/<header>.h and src/compat/net/mac80211.h already provide.
 *
 * Per findings.md Section 47, the rtw88-built compat layer's Linux-API
 * coverage is already broad (net/mac80211.h alone has 252 confirmed
 * cfg80211/wiphy/ieee80211 symbol references) — this header intentionally
 * does NOT redeclare struct ieee80211_hw, struct wiphy, sk_buff, etc. It
 * assumes those come from the existing compat headers and only adds what's
 * new/rtlwifi-specific.
 *
 * IMPORTANT — BUILD-TARGET WARNING, confirmed by live grep (not a
 * theoretical concern): mac80211.h already declares, and rtw88_compat.c
 * already DEFINES, these exact real mac80211 API function names:
 *   ieee80211_rx_irqsafe, ieee80211_rx_napi, ieee80211_tx_status_irqsafe,
 *   ieee80211_tx_status, ieee80211_free_txskb, ieee80211_scan_completed,
 *   ieee80211_stop_queues, ieee80211_wake_queues, ieee80211_stop_queue
 * CONFIRMED, not hypothetical: Feixiao is a single-target build
 * (Feixiao/rtw88.xcodeproj, Feixiao/Makefile — no separate RTL8188EE
 * target exists) and rtw88_compat.c has zero chip-family #ifdef guards
 * anywhere in it (grepped directly, only unrelated RTL8188EE_DBG_* register
 * #defines matched). Dropping rtlwifi_compat.c into this project
 * as-is, compiled alongside the existing rtw88_compat.c, WILL produce
 * duplicate-symbol link errors for all nine functions listed above —
 * this is the default outcome, not an edge case to guard against.
 *
 * This needs a real build-system decision before rtlwifi_compat.c is
 * added to any target, e.g.:
 *   - a genuinely separate Xcode target/kext product for RTL8188EE
 *     that excludes rtw88_compat.c from its source list, or
 *   - renaming this file's functions to a distinct rtlwifi_-prefixed
 *     set and wrapping mac80211.h's declarations differently per
 *     build, or
 *   - some other explicit mutual-exclusion mechanism.
 * Not resolved here — this is a project-structure decision, not
 * something to default silently in source.
 */

#ifndef RTLWIFI_COMPAT_H
#define RTLWIFI_COMPAT_H

/*
 * rtlwifi's core.c/pci.c reference tasklet_struct, request_irq(), and
 * friends. The existing compat/linux/interrupt.h shim already provides
 * these (built for the rtw88 port), but wifi.h — rtlwifi's own vendored
 * upstream master header — is left unmodified on purpose, to keep this
 * port diffable against upstream. Since this file is force-included
 * ahead of every rtlwifi driver translation unit (-include in
 * Makefile.rtl8188ee), pulling linux/interrupt.h in here has the same
 * effect as if wifi.h had included it, without touching vendored source.
 */
#include <linux/time.h>      /* time64_t — needed by wifi.h before interrupt.h/mac80211.h
                                 pull in anything transitively; Section 63.3 wired in
                                 interrupt.h but missed this one, causing wifi.h:1664
                                 "unknown type name 'time64_t'" (build-log confirmed). */
#include <linux/atomic.h>    /* atomic_t — same gap, wifi.h:1945 "unknown type name
                                 'atomic_t'" (build-log confirmed). */
#include <linux/interrupt.h>

/*
 * udelay/mdelay/usleep_range/msleep/etc. - compat/linux/delay.h already
 * has real, correct implementations (IODelay/IOSleep wrappers), but
 * nothing force-included it, and no rtlwifi driver .c file includes
 * it directly either (confirmed: only iopoll.h references delay.h,
 * and nothing includes iopoll.h). Went undetected at compile time
 * only because DRIVER_CFLAGS carries -Wno-implicit-function-
 * declaration: real rtlwifi source calling udelay()/mdelay() with no
 * declaration in scope got an implicit int-returning extern-linkage
 * declaration instead of an error, which then failed to link.
 * Confirmed via kmutil load: _udelay/_mdelay/_usleep_range all
 * appeared as genuinely unresolved symbols (findings.md Section
 * 88.1). Likely masking other similar gaps the same way.
 */
#include <linux/delay.h>
#include <linux/irqflags.h>
#include <linux/rcupdate.h>
#include <linux/random.h>

/*
 * fallthrough; — a C23/recent-kernel pseudo-keyword core.c uses as a
 * bare statement inside switch cases (real usage: `fallthrough;` on its
 * own line, no arguments). Not a real identifier or function — just a
 * marker for "no break here, this is intentional." No compat/linux/<header>.h
 * previously defined it, so it errored as an unknown identifier. A
 * no-op statement macro is the correct compat shim (matches upstream
 * Linux's own <linux/compiler_attributes.h> fallback definition when
 * the compiler doesn't support the fallthrough attribute).
 */
#ifndef fallthrough
#define fallthrough do {} while (0)
#endif

/* Forward declaration: real rtlwifi wifi.h (and btcoexist headers) use
 * `struct seq_file *` in debugfs callback prototypes without including
 * <linux/seq_file.h>. Declaring it here, at file scope, keeps those
 * prototypes referring to one shared type (clang -Wvisibility). The
 * full definition stays in linux/seq_file.h. */
struct seq_file;

#include "net/mac80211.h"   /* existing rtw88-built shim; provides
                                struct ieee80211_hw, struct wiphy,
                                struct ieee80211_ops, etc. Corrected
                                from an earlier "compat/net/mac80211.h"
                                path — COMPAT_DIR itself already IS
                                src/compat (both in the vendored-local
                                and, previously, the Feixiao-relative
                                Makefile setup), so a leading compat/
                                segment never resolved against either
                                -I path (findings.md Section 62). */

/*
 * Callback vtable, CONFIRMED against the real repo
 * (src/compat/rtw88_compat.c:363-365), full struct body:
 *
 *   struct rtw88_hw_callbacks {
 *       void (*rx_frame)(void *kext_hw, struct sk_buff *skb);
 *       void (*tx_status)(void *kext_hw, struct sk_buff *skb);
 *       void (*scan_done)(void *kext_hw, bool aborted);
 *   };
 *
 * This replaces the earlier draft, which only had rx_frame (inferred
 * from the ieee80211_rx_irqsafe call site alone) and left tx_status/
 * scan_done as unconfirmed TODOs. All three are now confirmed
 * one-for-one.
 */
struct rtlwifi_hw_callbacks {
    void (*rx_frame)(void *kext_hw, struct sk_buff *skb);
    void (*tx_status)(void *kext_hw, struct sk_buff *skb);
    void (*scan_done)(void *kext_hw, bool aborted);
};

/* hw lookup pair — findings.md Section 51.3 */
struct ieee80211_hw *wiphy_to_ieee80211_hw(struct wiphy *wiphy);
struct ieee80211_hw *rtlwifi_get_hw(void);

/* callback registration — CONFIRMED signature, src/compat/rtw88_compat.c:491 */
void rtlwifi_set_hw_callbacks(struct rtlwifi_hw_callbacks *cbs, void *kext_hw);

/* scan-wait accessor — findings.md Section 53.2/53.5, RESOLVED (Section
 * 55.2): reads rtl_mac(rtlpriv)->act_scanning directly. No longer
 * gated behind #error. */
bool rtlwifi_is_scanning(void);

/*
 * Diagnostics accessors for RTL8188EEIEEE80211.cpp's cmdGetState() — Bucket E,
 * findings.md Section 81.2/83.2. Same pattern as rtlwifi_is_scanning():
 * cast g_rtlwifi_hw->priv to struct rtl_priv* (real type, from the vendored
 * wifi.h, confirmed via rtl_hal()/rtl_efuse() macros at wifi.h:2755-2757)
 * and read the real fields, no invented layout.
 *
 * Signatures match RTL8188EEStateResult's actual field widths (RTL8188EEUserClient.hpp)
 * rather than wifi.h's native widths, to avoid a pointer-width mismatch at
 * the call site: fw_version is u16 both sides, but fw_sub_version is only
 * u8 in RTL8188EEStateResult (wifi.h's fw_subversion is u16) and tx/rx_byte_count
 * are u32 (wifi.h's txbytesunicast/rxbytesunicast are u64) — both narrowed
 * explicitly inside the .c function body, not via a raw pointer of the
 * wrong width handed across the call site.
 *
 * rtlwifi_get_chip_name() intentionally does NOT exist: wifi.h's struct
 * rtl_priv/rtl_hal/rtl_efuse carry no chip-name string anywhere (confirmed
 * by direct grep of the real header — only a read_chip_version() callback
 * and an hw_type enum, neither of which is a name string). The call site
 * fix drops this field rather than fabricate a value for it.
 */
void rtlwifi_get_fw_version(u16 *fw_version, u8 *fw_subversion);
void rtlwifi_get_stats(u32 *tx_bytes, u32 *rx_bytes);

/*
 * rtlwifi-side equivalents of rtw88_sw_scan_start/_switch_channel/
 * _complete() — findings.md Section 59.4/59 (this session). See the
 * corresponding block comment in rtlwifi_compat.c for the full
 * source-confirmed rationale, including the open radio_idx/config-
 * signature-arity question noted there.
 */
void rtlwifi_sw_scan_start(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
                            const u8 *mac_addr);
void rtlwifi_sw_scan_switch_channel(struct ieee80211_hw *hw);
void rtlwifi_sw_scan_complete(struct ieee80211_hw *hw, struct ieee80211_vif *vif);

/*
 * rate-control registry accessor — findings.md Section 66's rc.c fix
 * cluster. See the block comment on ieee80211_rate_control_register()
 * in rtlwifi_compat.c for why this exists and what's still unresolved
 * (no confirmed real call site for .get_rate/.rate_init yet).
 */
const struct rate_control_ops *rtlwifi_get_rate_control_ops(void);

/*
 * Bucket A (findings.md Section 81.2/85.4, handover THIRTEENTH UPDATE) —
 * the five rtw88_* names RTL8188EEIEEE80211.cpp calls that were never ported
 * to this rtlwifi-based tree. Each renamed rtlwifi_* below, confirmed
 * against a live read of the real rtlwifi core.c (see block comments in
 * rtlwifi_compat.c for the exact line numbers/evidence per function).
 */

/*
 * rtlwifi_register_vif() / rtlwifi_unregister_vif() — CONFIRMED no-ops.
 * Real rtl_op_add_interface()/rtl_op_remove_interface() (core.c:199-341)
 * already do 100% of rtlwifi's own vif-registration bookkeeping
 * (mac->vif assignment, set_network_type, HW_VAR_ETHER_ADDR, retry
 * limits) as a direct, unconditional part of their bodies — there is no
 * separate rtlwifi-side registration step left over for these to bridge
 * to. Kept as named stubs (not deleted) so the call sites in
 * RTL8188EEIEEE80211.cpp don't need restructuring, and so this reasoning is
 * visible at both ends rather than silently dropped.
 */
void rtlwifi_register_vif(struct ieee80211_vif *vif);
void rtlwifi_unregister_vif(void);

/*
 * rtlwifi_set_vif_sta() / rtlwifi_clear_sta() -- single-station bridge
 * backing ieee80211_find_sta()'s real implementation in
 * rtlwifi_compat.c. See that file's g_rtlwifi_vif/g_rtlwifi_sta comment
 * for the full rationale (why a scalar pointer, not a real RCU-protected
 * list, is correct for this driver).
 */
void rtlwifi_set_vif_sta(struct ieee80211_vif *vif, struct ieee80211_sta *sta);
void rtlwifi_clear_sta(void);


/*
 * rtlwifi_hw_scan_supported() — CONFIRMED always false. rtlwifi's
 * rtl_ops table (core.c, the .add_interface/.remove_interface table
 * dump at core.c:1888-1889 and surrounding members) has no hw_scan/
 * cancel_hw_scan entries anywhere — rtlwifi is sw_scan-only
 * (rtl_op_sw_scan_start/_complete, core.c:1410/1444), a genuine
 * architectural difference from rtw88's firmware-offload scan
 * (handover item 28). Not a per-hw runtime query; a static fact about
 * this driver family.
 */
bool rtlwifi_hw_scan_supported(struct ieee80211_hw *hw);

/*
 * rtlwifi_connect_hw_setup() / rtlwifi_restore_connected_hw() —
 * rtlwifi-side equivalents of rtw88_connect_hw_setup()/
 * _restore_connected_hw(). Per RTL8188EEIEEE80211.cpp's own existing
 * comments (doAuthenticate(), restoreConnectedChannel()), these
 * exist specifically to set channel + BSSID WITHOUT going through
 * hw->ops->config()/bss_info_changed() — CONFIRMED via live core.c
 * read that the normal mac80211-ops path risks exactly the stall
 * these were written to avoid: rtl_op_bss_info_changed()'s
 * BSS_CHANGED_BSSID branch (core.c:~1246) sits in the same function
 * that calls rtl_lps_leave(hw, true) (core.c:1143) when the link goes
 * down — a polling-read wake sequence, same hazard class already
 * documented for other MMIO-read paths in this project.
 *
 * Both functions instead call directly into rtlpriv->cfg->ops
 * (rtl_hal_ops) — switch_channel() and set_hw_reg(HW_VAR_BSSID) —
 * the same per-chip internal calls rtl_op_config()/
 * rtl_op_bss_info_changed() make internally, just without the
 * surrounding mac80211-ops-layer logic that carries the stall risk.
 * This is a deliberate, narrow exception to this file's general rule
 * of not reaching into rtlpriv->cfg->ops directly (see
 * rtlwifi_sw_scan_switch_channel()'s comment for the general rule) —
 * here it's the entire point, not a shortcut.
 *
 * FIXED (post-108 real-hardware connect investigation): this function
 * now sets rtlphy->current_channel = hw->conf.chandef.chan->hw_value
 * before calling switch_channel(), mirroring real core.c:752. Previously
 * it called switch_channel() without ever setting current_channel first —
 * the chip-specific switch_channel() (rtl88e_phy_sw_chnl()) reads
 * rtlphy->current_channel directly, not hw->conf.chandef, so the channel
 * switch was silently a no-op (stayed on whatever channel was already
 * active). Confirmed via [authrxdiag]: zero frames ever arrived from the
 * target BSSID during the auth window, while unrelated APs' beacons kept
 * arriving normally, proving we never left the prior channel.
 *
 * Remaining known simplification, flagged not hidden: real core.c's
 * channel-switch branch (core.c:625-753) also derives 20/40/80MHz
 * bandwidth state (mac->bw_40/bw_80, cur_40_prime_sc, etc.) from
 * hw->conf.chandef, and calls set_channel_access()/set_bw_mode() after
 * switch_channel(). Neither function below replicates that (this port
 * has no 40/80MHz negotiation path elsewhere either, so this matches
 * the existing scope) — worth revisiting if 40MHz-capable APs show
 * connect issues later, but not blocking for the 20MHz case.
 */
void rtlwifi_connect_hw_setup(struct ieee80211_hw *hw,
                               struct ieee80211_vif *vif,
                               const u8 *bssid);
void rtlwifi_restore_connected_hw(struct ieee80211_hw *hw,
                                   struct ieee80211_vif *vif,
                                   const u8 *bssid);

/*
 * rtl_beacon_statistic() -- real upstream function, EXPORT_SYMBOL_GPL'd
 * from base.c:1899, already compiled into this port (base.o links in
 * cleanly, confirmed 0 undefined symbols per the Twentieth Update).
 * Forward-declared here (base.h itself is not included anywhere in this
 * port's kext sources) purely to give RTL8188EEIEEE80211.cpp visibility to
 * call it.
 *
 * findings.md Section 109.7-109.8 ("AP off, try to reconnect now" false
 * disconnect): confirmed via source read that rtl_watchdog_wq_callback()
 * (base.c:2039) declares the link dead after 10s of
 * (link_info.bcn_rx_inperiod + link_info.num_rx_inperiod) == 0.
 * num_rx_inperiod is only ever incremented in real rtlwifi's own PCI/USB
 * RX interrupt handlers (pci.c:769, usb.c:404/446) -- neither of which
 * this port uses, since RX is driven by this port's own IOKit interrupt
 * path (RTL8188EEPCIDevice.cpp) instead. bcn_rx_inperiod is only ever
 * incremented by THIS function, which real per-chip RX-mgmt-frame
 * handling is expected to call for every beacon/probe-response received
 * from the currently-associated BSSID while linked -- this port's own
 * processRxMgmt() beacon/probe-resp case (RTL8188EEIEEE80211.cpp) never
 * called it. Net effect: both counters were permanently stuck at 0
 * regardless of real traffic, so this watchdog was guaranteed to
 * false-positive exactly 10s into every single successful connection,
 * independent of actual link health. Fix: call this from
 * processRxMgmt()'s beacon/probe-resp case whenever _state ==
 * RTL8188EE_STATE_CONNECTED, mirroring real per-chip call sites (e.g.
 * rtl_pci_rx_interrupt() calling it for every RX'd beacon/probe-resp,
 * regardless of PCI-specific vs. this port's IOKit-specific RX plumbing
 * around it -- the call itself is generic mac80211/rtlwifi-layer code,
 * not PCI-interrupt-specific). This function already internally checks
 * link_state >= MAC80211_LINKED, opmode == STATION, real beacon/
 * probe-resp frame type, minimum length, and BSSID match against
 * rtlpriv->mac80211.bssid -- so it is safe to call unconditionally on
 * every beacon/probe-resp RX'd while connected; it no-ops correctly on
 * anything not actually from our own AP.
 */
void rtl_beacon_statistic(struct ieee80211_hw *hw, struct sk_buff *skb);

/*
 * findings.md Section 87 (RTL8188EEPCIDevice.cpp's own unported-symbol
 * gap, Section 77's original catalogue corrected and closed). Each
 * function below grepped against real rtlwifi source before writing,
 * same discipline as the RTL8188EEIEEE80211.cpp Buckets. Full evidence in
 * rtlwifi_compat.c's block comments; summary here.
 */

/*
 * rtlwifi_compat_init()/_exit() — CONFIRMED no-ops. rtlwifi has no
 * module-level init/exit of its own to mirror (live grep for
 * pci_register_driver/struct pci_driver/probe=/remove= in real pci.c
 * returned zero hits — this port already replaces that whole
 * Linux-PCI-subsystem layer with IOKit, established in earlier
 * sections). The workqueues this function's call site comment
 * ("Initialise compat runtime (workqueues, timers)") refers to
 * (system_wq/system_long_wq) are static file-scope storage — always
 * valid from kext load, no runtime creation step exists to call.
 */
void rtlwifi_compat_init(void);
void rtlwifi_compat_exit(void);

/*
 * rtlwifi_force_wifi_only() — CONFIRMED no-op, for a stronger reason
 * than "no mechanism exists": for RTL8188EE specifically,
 * rtl88e_get_btc_status() (real chip source, rtl8188ee/sw.c,
 * compiled as-is into this port per DRIVER_SRCS) is hardcoded
 * `return false;` unconditionally — this chip has no BT-coexistence
 * hardware/logic at all. Real rtlwifi's own init path
 * (pci.c:1711-1717) already takes the wifi-only branch
 * (btc_ops->btc_init_variables_wifi_only) automatically whenever
 * get_btc_status() is false — for this chip, that is the *only* path
 * it can ever take. There is nothing to force; it already always
 * happens.
 */
void rtlwifi_force_wifi_only(void);

/*
 * rtlwifi_be_tx_avail() — real equivalent of the BE-ring free-slot
 * count RTL8188EEPCIDevice.cpp uses for TX backpressure. rtl8188ee's
 * hal_ops has no get_available_desc implementation (real rtl_hal_ops
 * member exists at wifi.h:2264, but grep against rtl8188ee/<file>.c for it
 * returns zero hits), so this uses the real mechanism rtlwifi itself
 * falls back to internally: struct rtl8192_tx_ring's own entries/
 * queue fields (pci.h:128-137), read the same way
 * _rtl_pci_tx_chk_waitq() does at pci.c:417-419
 * (`ring->entries - skb_queue_len(&ring->queue)`), for the BE queue
 * specifically (BE_QUEUE == 1, pci.h:24).
 */
unsigned int rtlwifi_be_tx_avail(void);

/*
 * rtlwifi_debug_dump_tx_state() — diagnostic dump of the same BE-ring
 * state rtlwifi_be_tx_avail() reads, plus cur_tx_wp/cur_tx_rp
 * (pci.h:137-138), for the debug timer's stall diagnostics.
 */
void rtlwifi_debug_dump_tx_state(void);

/*
 * rtlwifi_set_tx_resume_cb() — registers the callback
 * RTL8188EEPCIDevice.cpp wants fired when TX ring slots free up. Real
 * rtlwifi's own TX-complete path (_rtl_pci_tx_isr, pci.c:450) signals
 * exactly this event via the real mac80211 API
 * ieee80211_wake_queue(hw, queue) (pci.c:540) — CONFIRMED that name
 * is declared in this port's mac80211.h (line 1429) but, unlike its
 * three siblings (ieee80211_stop_queues/wake_queues/stop_queue, all
 * confirmed-deliberate no-ops per the comment above them), has NO
 * definition anywhere in this file — a real gap, not a deliberate
 * no-op. Fixed by giving ieee80211_wake_queue() a real body that
 * fires the registered callback, making it the actual, correct hook
 * point rather than inventing a parallel bespoke mechanism.
 */
void rtlwifi_set_tx_resume_cb(void (*cb)(void));

/*
 * rtlwifi_do_interrupt() -- real ISR body: disable -> read-and-clear
 * ISR -> drain RX ring (rtl8188ee's pdesc-only path) -> re-enable.
 * Port of _rtl_pci_interrupt() (pci.c:835) + _rtl_pci_rx_interrupt()'s
 * pdesc branch (pci.c:647). See findings.md Section 96.4-96.6.
 *
 * Caller (RTL8188EEPCIDevice::handleInterrupt(), via
 * RTL8188EEIEEE80211::handleInterrupt()) must call this and nothing else
 * on the real hardware interrupt path. Do NOT reintroduce a call to
 * the old rtw88_trigger_interrupt() no-op stub alongside or instead of
 * this -- that stub never touches the chip's ISR register, which is
 * what caused the confirmed-on-hardware interrupt storm this function
 * fixes (96.5).
 *
 * Returns true if an RX-related interrupt bit (RTL_IMR_ROK/RDU) was
 * seen this call. Informational only -- the RX drain, if any, has
 * already happened by the time this returns.
 */
bool rtlwifi_do_interrupt(void);

/*
 * rtlwifi_mark_interface_started() -- sets RTL_STATUS_INTERFACE_START
 * on rtlpriv->status, the same bit real rtl_pci_probe() (pci.c:2234)
 * sets right before returning success. This compat build's probe path
 * doesn't reach that exact tail, so rtl_op_start() (core.c:118) was
 * silently no-op'ing on its own status-bit guard -- see the call site
 * in RTL8188EEIEEE80211::start() for the full trace. Must run once, after
 * a successful rtl_pci_probe(), before the first _hw->ops->start()
 * call. Kext .cpp files can't set this bit directly: struct rtl_priv
 * is only forward-declared on that side, not fully visible the way it
 * is here (this file already #includes the real wifi.h).
 */
void rtlwifi_mark_interface_started(void);

/*
 * rtlwifi_mark_rx_activity() -- increments rtlpriv->link_info.num_rx_inperiod,
 * the counter real rtlwifi's own PCI/USB RX interrupt handlers
 * (pci.c/usb.c) bump on every RX interrupt. This port's RX is driven by
 * its own IOKit interrupt path instead, so that counter was permanently
 * stuck at 0 (findings.md Section 109.7-109.8). rtl_watchdog_wq_callback()
 * (base.c) declares the AP dead after 10s of
 * (link_info.bcn_rx_inperiod + link_info.num_rx_inperiod) == 0, so
 * without this, a burst that starves beacons specifically (even with
 * real data still flowing) can still force a disconnect -- the beacon
 * fix (rtl_beacon_statistic(), called from processRxMgmt()) only ever
 * covered half of that OR condition. Call once per accepted data frame
 * from processRxData(); kext .cpp files can't touch rtlpriv->link_info
 * directly for the same forward-declaration reason documented on
 * rtlwifi_mark_interface_started() above.
 */
void rtlwifi_mark_rx_activity(struct ieee80211_hw *hw);

/*
 * rtlwifi_log_rcr_state() -- TEMPORARY DIAGNOSTIC (2026-08-26). Logs the
 * software-believed rtlpci->receive_config next to a live MMIO readback
 * of REG_RCR, plus the two RCR_CBSSID_* bits, via IOLog/dmesg (prefix
 * "rtw88: rcr-diag:"). See the definition in rtlwifi_compat.c for the
 * full findings.md Section 97 follow-up rationale. Call once, right
 * after hw->ops->start() returns in RTL8188EEIEEE80211::start() -- not a
 * hot path, no rate-limiting needed. Kext .cpp files can't read
 * rtlpci->receive_config or call rtl_read_dword() directly: struct
 * rtl_priv/rtl_pci are only forward-declared on that side, not fully
 * visible the way they are here (this file already #includes the real
 * wifi.h) -- same reason rtlwifi_mark_interface_started() above exists
 * as an exported compat function instead of inline kext code. Strip
 * once RCR is confirmed correct or the real bug is found here, per this
 * project's own standing rule about not leaving permanent unconditional
 * log spam (95.4/96.1 precedent).
 */
void rtlwifi_log_rcr_state(void);

/*
 * rtlwifi_log_iqk_lc_state() -- TEMPORARY DIAGNOSTIC (2026-08-26). Logs
 * struct rtl_phy's IQK/LC calibration bookkeeping (iqk_initialized,
 * lck_inprogress, and the eight power-tracking registers reg_e94
 * through reg_ecc) via IOLog/dmesg (prefix "rtw88: iqklc-diag:"). See
 * the definition in rtlwifi_compat.c for the full findings.md Section
 * 98 follow-up rationale -- this is the next suspect after RCR was
 * ruled out. Call once, same call site and same one-shot-after-
 * start() discipline as rtlwifi_log_rcr_state() immediately above.
 * Kext .cpp files can't reach rtlpriv->phy directly for the same
 * struct-visibility reason documented on rtlwifi_log_rcr_state().
 * Strip once IQK/LC is confirmed correct or the real bug is found
 * here, per this project's own standing rule about not leaving
 * permanent unconditional log spam (95.4/96.1 precedent).
 */
void rtlwifi_log_iqk_lc_state(void);

/*
 * rtlwifi_add_tx_bytes() -- see findings.md Section 100 for the RX-side
 * version of this same bug (rx_byte_count stuck at 0) and its root
 * cause. tx_byte_count has the identical gap: real rtlwifi increments
 * rtlpriv->stats.txbytesunicast deep inside its own TX-completion
 * accounting, which this port's direct-dispatch TX path
 * (RTL8188EEIEEE80211::txDataFrame() -> _hw->ops->tx(), findings.md
 * Section 52.2 -- deliberately bypasses rtlwifi's own TX entry point,
 * mirroring the RX-side bypass) never reaches. Unlike the RX side,
 * there is no single shared choke point on the C++ side (three
 * separate call sites -- txMgmtFrame/txNullFunc/txDataFrame -- each
 * build their own skb and call _hw->ops->tx() directly), and .cpp
 * files can't reach rtlpriv->stats directly (same struct-visibility
 * reason documented on rtlwifi_mark_interface_started() above). This
 * function is the bridge: call it once from txDataFrame(), right
 * after _hw->ops->tx() returns, passing the frame's data-payload
 * length. Deliberately NOT called from txMgmtFrame()/txNullFunc() --
 * real rtlwifi's txbytesunicast tracks unicast *data* traffic
 * specifically (matching rxbytesunicast's own read-side comment in
 * rtlwifi_get_stats()), not management/control frame overhead, so
 * only the data-TX path increments it, mirroring that semantic.
 */
void rtlwifi_add_tx_bytes(u32 len);

#endif /* RTLWIFI_COMPAT_H */
