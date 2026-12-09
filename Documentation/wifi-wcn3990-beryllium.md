# POCO F1 WCN3990 prerequisites — offline review

**WCN3990 is physically present, but its startup path is not ready.** The
[completed native firmware-read probe](firmware-storage-probe-beryllium.md)
cleared a storage prerequisite only. It did not load firmware, authenticate it,
validate radio-reserved RAM, start a remote processor or exercise the radio.

This note records the current source comparison and an implementation contract;
it is **not an implemented readiness check, resource-registration patch or boot
recipe**. No new radio capability, enabling arguments or hardware round is part
of this documentation change. Keep active EFI unchanged; current provisional
GPU RAM-test baseline requests596MHz.
GPU completion/rendering and framebuffer allocation failures remain separate.

## Reference identity and scope

Paths below are relative to the `hakios-beryllium` workspace unless they begin
with `drivers/`, `kernel/`, `tools/` or `arch/`, which are in this kernel repository.
Line numbers describe the uncommitted source snapshot inspected for this note.
The kernel repository base is `7b7364e99d44464f295d0f42a876e1a1ff872e10`;
that commit alone does not identify the working changes.

The selected `ref-linux` files are local mainline reference snapshots, not a
complete Linux source tree. An exact upstream tag/commit for those copies has
not been established here; the hashes identify the actual files compared:

| Local reference | SHA256 |
| --- | --- |
| `ref-linux/sdm845.dtsi` | `34a4938037a7eeb841827141417e8f9c6846b47cc0f5efebbd4e1c5c7eb9fc39` |
| `ref-linux/sdm845-xiaomi-beryllium-common.dtsi` | `4f75301f2625480b97fd5bd10419f3a58640b7cc5d896d17d57025cf71193563` |
| `dipper-extract/mi8_rproc.c` | `07a93481144f1dea7a2aa576b63d31df1e774dd4d159b71d7767c97ca432b6c8` |
| `dipper-lx/wifi/lx/src-ath10k/lx_ath10k_bus.c` | `2f05a11da3ed272dd7d86a50a815a1cc3cb3c946da3c30d2724f6d305601b6af` |
| `beryllium/board.dts` | `dac911ea7bcad810e89346b6ae987e7b527eb30dcf78e9c6932cf660cac6025e` |
| `beryllium/soc.dtsi` | `695b894484e539841c7fba420a1a43679fa86b5153a4af6e1921ba535be21c73` |

`dipper-lx` is an extracted reference without Git revision metadata; the external
`beryllium` repository has no HEAD commit. Dipper's experiment comments are
useful provenance for its implementation, not validation on POCO F1. The
reference-only `dipper-xnu` tree must remain untouched. No independent delegated
review completed; the findings here are local source inspection, not hardware
validation.

## SoC resources versus board wiring

The SoC supplies the bus/register/interrupt layout. The board supplies power
wiring, calibration/quirks and reserved-memory placement. Neither belongs in a
board-name branch inside shared LX callbacks.

| Resource | SDM845/beryllium reference | Current gap |
| --- | --- | --- |
| Radio/bus | `qcom,wcn3990-wifi`, SNOC | Existing `wifi.radio_model` documents only WCN6750 and PCIe WCN6855; absent data defaults to model 0. Do not reinterpret that default as WCN3990. |
| MMIO | `0x18800000`, length `0x00800000` | ath10k's synthetic resource has this window, but shared LX mapping asks WCN6750's capability-gated `0x61e00000`/2-MiB callback. |
| CE interrupts | SPI 414–425, **level high**; GIC INTID 446–457 | Shared LX attaches edge-triggered lines and obtains its first INTID only through the WCN6750/MSI path. |
| Apps SMMU | Base `0x15000000`; stream ID `0x0040`, mask `0x1` (covers `0x40`/`0x41`) | A stream identifier is not a DMA mapping or ownership policy; imported identity translation is not wired into shared LX. |
| RF reference clock | RPMh `RF_CLK2`, consumer name `cxo_ref_clk_pin` | ath10k clock enable/disable compatibility calls are no-ops; an object named `xo` is not a clock vote. |
| Calibration | `xiaomi_beryllium` | Missing from the synthetic ath10k node. A readable `bdwlan.*` file does not select or validate the correct calibration. |
| Host-cap policy | `qcom,snoc-host-cap-skip-quirk` | Synthetic ath10k node instead advertises the 8-bit quirk; imported WLFW hardcodes skip and 8-bit flags separately. |

Reference anchors: `ref-linux/sdm845.dtsi:5577–5598` and
`ref-linux/sdm845-xiaomi-beryllium-common.dtsi:674–684`. The external SoC package
already gives the SMMU base at `beryllium/soc.dtsi:35–37`, but neither external
package declares a WCN3990 startup capability or a complete resource contract.
The board's feature list at `beryllium/board.dts:17–18` includes neither Wi-Fi nor
ADSP readiness.

### Five supplies, not four

The board reference connects all five ath10k supply names:

| Consumer supply | PM8998 / RPMh name | Reference voltage |
| --- | --- | --- |
| `vdd-0.8-cx-mx` | L5 / `ldoa5` | 800,000 µV |
| `vdd-1.8-xo` | L7 / `ldoa7` | 1,800,000 µV |
| `vdd-1.3-rfa` | L17 / `ldoa17` | **1,304,000 µV** |
| `vdd-3.3-ch0` | L25 / `ldoa25` | 3,300,000–3,312,000 µV |
| `vdd-3.3-ch1` | L23 / `ldoa23` | 3,300,000–3,312,000 µV |

Voltage definitions are at
`ref-linux/sdm845-xiaomi-beryllium-common.dtsi:176–185,208–211,226–241`;
the consumer wiring is at lines 677–681. Imported
`drivers/board/mi8_rproc.c:4356–4385` has only L5/L7/L17/L25 and uses 1300 mV for
L17, matching `dipper-extract/mi8_rproc.c:4640` rather than this board reference.
Do not silently round 1304 mV down to 1300 mV. Validate the regulator's supported
setpoints, command-database resolution and vote units before any power operation.

`kernel/lx/src-ath10k/lx_ath10k_bus.c:98–119` recognizes five supply names and
hands out dummy regulator/clock objects. The actual bulk enable/disable functions
in `kernel/lx/include-ath10k/linux/regulator/consumer.h:6–7` and
`kernel/lx/include-ath10k/linux/clk.h:6–7` do nothing. This does not implement
power management. A future path needs one explicit power owner, RF_CLK2 voting,
validated ordering/settling, partial-failure rollback and teardown. DTS wiring
alone does not prove the imported order or timing is correct.

## Reserved memory is a blocker, not an address substitution

| Region | Beryllium reference | Imported assumption |
| --- | --- | --- |
| WLAN MSA | `0x8e300000`, 1 MiB, `no-map` | `0x8c100000`, 1 MiB |
| RMTFS | `0xf6301000`, 2 MiB, `no-map`, client 1, `MSS_MSA` VMID | `0x8bf00000`, 2 MiB, described as unused camera RAM |
| ADSP | `0x8c500000`, 30 MiB, `no-map` | Must be audited with the separate audio/remoteproc path; Wi-Fi presence must not enable it. |
| MPSS / MBA | `0x8e400000`/120 MiB; `0x96900000`/2 MiB, both `no-map` | MSS authentication/staging and ownership need the same end-to-end audit. |

Reference anchors:
`ref-linux/sdm845-xiaomi-beryllium-common.dtsi:85–138`. Imported constants are
`drivers/board/mi8_rproc.c:2188–2189,2853–2854`. In particular, RMTFS is mapped,
zeroed and shared at lines 3303–3308; a wrong constant can corrupt memory before
Wi-Fi reports readiness. MSA assignments at lines 3093–3111 target MSS_MSA/WLAN
and, for nonsecure regions, WLAN_CE. They are privileged ownership transitions,
not evidence that the source address is safe on this board.

Before staging, zeroing, mapping or assigning any such region:

1. Establish which boot firmware owns it and which secure/nonsecure access and
   VMID transitions are permitted. Dipper's comments about failures at
   `0x8e300000` cannot override beryllium's reference reservation.
2. Carry the reservation through the actual EFI memory map, loader allocations,
   low-DMA pool and XNU's physical-memory accounting. The loader chooses a free
   conventional-memory window in `arch/arm64/boot/src/window.c:75–123` and also
   allocates low DMA memory at lines 125–144. Merely adding a board descriptor or
   a `no-map` label to a source file does not prove either allocator excludes it.
3. Validate bounds, overflow, alignment and overlap against all reservations,
   payloads and general RAM allocations. Fail closed on missing ownership or
   exclusion evidence, including a forced physical-window override.
4. Define rollback and warm-stop policy without reclaiming pages still owned or
   reachable by firmware. The imported warm-stop MSA retention at
   `drivers/board/mi8_rproc.c:3099–3101` also needs lifecycle review.

Do not touch these regions to discover whether they are safe. The successful
storage probe used ordinary kernel allocations and supplies no evidence for
these requirements.

## Startup and shared LX gaps

### A negative feature test is not authorization

`drivers/board/drivers.c:157–159` enters the imported audio/remoteproc path when
both WCN6750 and ADSP features are absent. Thus an unknown or incomplete platform
can reach it precisely because it has no declarations. That must become a
positive, peripheral-specific readiness check, including checks inside callable
entry points; it must not be fixed by claiming this board has WCN6750 or a usable
ADSP.

`mi8_rproc_init()` calls `RedwoodOLYHALStart()` before parsing arguments
(`drivers/board/mi8_rproc.c:4425`), but its current compatibility implementation
is **empty** (`drivers/board/mi8_compat.c:66–69`). That call alone is not evidence
of hardware initialization. The concrete early side effect is different:
`mi8rp_wlfw=4` powers supplies at `mi8_rproc.c:4480–4485`, before MSS or diagnostic
step dispatch. An early readiness gate must cover that path too.

Current dependency arguments explain the missing path; they are not instructions
to enable it:

- `mi8rp_mss` selects the imported MSS path; services only create WLFW when
  `mi8rp_wlfw` is nonzero (`mi8_rproc.c:3336` and following).
- `mi8rp_lx`, `mi8rp_lxirq` and the WLAN SMMU mode are parsed inside
  `modem_wlfw_start()` (`mi8_rproc.c:3231–3234`). `mi8_lx_turn()` waits for
  `wl_fw_ready` before starting LX (lines 3067–3074).
- ath10k's `lx_start()` requires `wifi_lx=2` (its code accepts values at least 2;
  `kernel/lx/src-ath10k/lx_ath10k_bus.c:449–453`). Merely selecting the ath10k
  object or setting `mi8rp_lx` does not satisfy this check.
- Imported `mi8rp_wsmmu=3` describes identity translation and
  `mi8_wsmmu_map()` exposes it; neither proves safe DMA mappings or cleanup.
- `mi8rp_step=5` is not the isolated storage diagnostic and does not neutralize
  the earlier power/MSS dispatch. Keep enabling arguments out of the active EFI.

### Route a backend, not just an MMIO constant

`drivers/board/lx.c` still sends shared callbacks to `hakios_wifi_*`:

| Operation | Current call site | Needed WCN3990 boundary |
| --- | --- | --- |
| DMA pool mapping | `lx_os_radio_memory()`, lines 87–124 | Validated WCN3990 DMA/SMMU owner; failure must not return a synthetic usable address. |
| Register mapping | `lx_os_map_registers()`, lines 131–145 | Descriptor-bounded SNOC window, overflow-safe; never fallback to the WCN6750 aperture. |
| Firmware files | `lx_os_firmware()`, lines 272–284 | Correct board/firmware provider and explicit file lifetime/serialization contract. |
| Remote readiness | `lx_os_rproc_boot()`, lines 286–290 | The matching WLFW/remoteproc state, not WCN6750's DSP/GLINK state. |
| MAC address / early network | Lines 292–296 and 408–416 | Validated device-specific address and readiness; physical presence alone must not attach a usable radio. |
| IRQ configuration | Lines 499–539 | Wired CE descriptor with count 12, level-high trigger and INTIDs 446–457; do not map a GIC MSI doorbell for SNOC. |

The WCN6750 window is explicitly gated in `drivers/board/wifi.c:3152–3162`;
its DMA/MSI and firmware/DSP implementations are at lines 3712–3791. The imported
WCN3990 helpers are declared in `drivers/board/mi8_lx.h:26–32`, but shared LX
does not route to them. In particular, `lx_irq_first` is currently initialized
only by `lx_os_irq_msi()`; ath10k's wired request path cannot be repaired by
changing the trigger boolean alone. Preserve working WCN6750/PCIe behavior in
their own backend instead of globally changing all IRQs to level-triggered.

### Select and identify the linked object explicitly

Update: `kernel/build.sh` now uses explicit `WIFI_BACKEND=ath10k|ath11k|none`,
default **none**; the older behavior described below is replaced. Requested
missing objects fail. `kernel/lx/select_backend.py` records path and SHA256;
successful make saves `BUILD/obj/hakios-wifi-selection.json`. The production
relink block invalidates stale links on identity changes, including to none and
content changes with preserved mtimes. `workbench/wifi_backend_selection_test.py`
exercises the actual selector and extracted production relink block. These
host tests pass; full kernel link and runtime object identity remain unvalidated.
This is build plumbing, not functional radio startup or provenance verification.

Previously `kernel/build.sh` preferred any existing `ath11k.o`, falling back to
`ath10k.o` only when ath11k was absent. Directory leftovers therefore selected the
driver rather than the board/build configuration. Both objects export the same
LX entry points; presence of one object does not identify the runtime backend.

The build selection described above addresses explicit choice, missing objects,
content identity and relinking (including to none). Runtime selection must reject a
backend/object mismatch before any firmware, MMIO, DMA or IRQ operation. Do not
delete the ath11k object to make this board appear to select ath10k.

`kernel/lx/build-ath10k.sh:7,15–22` also copies a local Linux source directory
without pinning its version and reuses an existing copy. Record the exact source
revision/content and build inputs before treating a built object as reproducible.
The selected `ref-linux` DTS directory is not that complete ath10k source tree.

### Keep board quirks consistent across providers

`kernel/lx/src-ath10k/lx_ath10k_bus.c:38–48` has a hardcoded synthetic node,
8-bit host-cap quirk and no calibration variant. Separately,
`drivers/board/mi8_rproc.c:3223–3224` hardcodes both `skip_host_cap=true` and
`host_cap_8bit=true`; `mi8_wlfw.c:321–324` sends HOST_CAP only when skip is false.
Thus the 8-bit setting is inactive in that current skipped exchange, not evidence
that this board needs both quirks. Generate both providers from one board policy.

The imported `wl_board_name()` at `mi8_rproc.c:3114–3138` includes dipper/Android
board-ID naming assumptions. Preserve rejection of an unknown board file and
audit that selection against beryllium calibration and firmware provenance;
the seven-file read probe did not determine which file the radio should use.

## Safe positive registration contract and next offline patch

Use three distinct states rather than treating known addresses as permission:

1. **Present/described:** passive board/SoC identity and resource data only.
   Parsing, generation and validation must cause no MMIO, firmware reads,
   allocator reservations, ownership changes, power votes, IRQ attachment,
   synthetic platform probe or usable-network registration.
2. **Startup-ready:** an explicit positive peripheral gate, false for unknown,
   incomplete or mismatched boards. Require the correct compiled object/backend,
   validated resources, reservation ownership and allocator exclusion, power/
   clock implementation, firmware/calibration policy and lifecycle contracts.
   A boot argument cannot promote presence into readiness. Keep beryllium false
   while any of these prerequisites is unresolved; gate audio independently.
3. **Running:** only after an explicit authorized startup request and successful
   staged initialization. Publish runtime capabilities from actual state, unwind
   partial failures and do not report success from compatibility no-ops.

The next implementation can be developed and tested entirely offline:

- Add portable passive SNOC resource/board descriptors and strict schema checks
  in `tools/boards.py` and `drivers/board/board.h`. Existing `wifi` has only three
  supply slots and no WCN3990 resource contract; do not overload WCN6750's model
  or feature bit. Resource descriptions must not automatically set readiness or
  emit enabling boot arguments.
- Add positive gates before imported peripheral side effects, then explicit LX
  backend routing and explicit build-object selection. Leave unfinished
  operations unsupported and beryllium startup disabled, rather than replacing
  one silent fallback with another.
- Host-test missing/unknown descriptors, presence-without-readiness, arguments
  attempting to override gates, object/backend mismatch, malformed/overlapping
  reservations, MMIO bounds, SID masks, supply/clock omissions, all 12 wired
  IRQs and partial teardown. Assert **zero hardware-facing callback calls** in
  denied cases; retain WCN6750/PCIe regressions and the storage-isolation tests.
- Update assembled XNU only through `kernel/assemble.sh --update` if source
  changes are later built. Do not edit assembled files or the reference tree.

This plan does not resolve reservation ownership by itself and does not authorize
radio startup or another boot. Keep the checksummed preparation artifact and the
completed four-slot captures intact. Any later hardware work needs explicit
authorization, serial-qualified POCO F1 targeting and a separately inspected
temporary RAM-boot image; never operate the Pixel 7. Loader block-protocol/raw
logging changes also remain deferred: on the tested ROM, GPT `logdump` is live
Android `/metadata`, not a scratch log partition. See the
[storage result and logging prohibition](firmware-storage-probe-beryllium.md).
