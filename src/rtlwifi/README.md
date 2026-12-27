# src/rtlwifi: vendored upstream Linux driver

This is a copy of Linux `drivers/net/wireless/realtek/rtlwifi/` (GPL-2.0).
**Don't edit files in this tree.** The port's value depends on running the
real upstream code. Compatibility fixes belong in `src/compat/` and
behavioral glue in `src/macos/`. (This README is the only non-upstream file
here.)

## What is actually compiled

`Makefile.rtl8188ee` builds only these 20 files, matching upstream's
Kbuild `rtlwifi-objs` + `rtl_pci-objs` + `rtl8188ee-objs` (findings §58):

| Group | Files |
|---|---|
| Shared core | `base.c cam.c core.c debug.c efuse.c ps.c rc.c regd.c stats.c` |
| PCI bus glue | `pci.c` |
| Chip | `rtl8188ee/{dm,fw,hw,led,phy,pwrseq,rf,sw,table,trx}.c` |

**Not compiled**, present only because the whole upstream directory was
copied: `usb.c`, `btcoexist/`, `rtl8192c*/`, `rtl8192d*/`, `rtl8192ee/`,
`rtl8192se/`, `rtl8723*/`, `rtl8821ae/`, and the upstream `Makefile`/`Kconfig`.
Edits there have no effect on the kext.

## Things worth knowing about this code

- Entry point used by the kext: `rtl_pci_probe()` (`pci.c`), called with
  `rtl88ee_hal_cfg` (`rtl8188ee/sw.c`) as the `driver_data`.
- Chip operations are reached through `rtlpriv->cfg->ops` (`rtl8188ee_hal_ops`
  in `sw.c`). Generic mac80211 ops are `rtl_ops` in `core.c`.
- Default module parameters (`rtl88ee_mod_params`, `sw.c`): `fwctrl_lps` and
  `swctrl_lps` are **false** (the `MODULE_PARM_DESC` text says otherwise and
  is wrong), `inactiveps` is **true** (findings §120).
- The kext doesn't use upstream's PCI interrupt handler
  (`_rtl_pci_interrupt`), its RX handler (`_rtl_pci_rx_interrupt`), or its
  TX-complete handler (`_rtl_pci_tx_isr`). Equivalents are re-implemented in
  `src/compat/rtlwifi_compat.c` (`rtlwifi_do_interrupt`,
  `rtlwifi_pci_tx_isr`). Compare against the upstream versions when you
  debug RX/TX ring behavior.
- `pci.h` and `usb.h` here share names with shim headers in
  `src/compat/linux/`. Build include order makes these files win (§87).

The upstream kernel version these files were taken from isn't recorded. If
you re-vendor, note the kernel tag in this README.
