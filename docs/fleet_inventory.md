---
type: reference
project: omi-firmware
updated: 2026-12-07
---

# Pendant fleet inventory

Source of truth for which firmware build runs on which pendant. Update it on every DFU.
Every DFU'd build must carry a unique DIS firmware revision string (`CONFIG_BT_DIS_FW_REV_STR`
in `omi/firmware/omi/omi.conf`). The relay reads that string after reconnect and reports it
as `firmware_version` in its `health_snapshot`; that is the only remote proof of what booted.
The 2026-09-12, 09-14, and 09-21 builds all said "3.0.21", so none of them can be told apart
remotely. 3.0.22 is the first build with a unique string.

## Devices

| Device | MAC | Pre-F1 version (live) | Pre-F1 app build | Post-F1 version | F1 DFU record(s) |
|---|---|---|---|---|---|
| (retired) | C2:F5:BE:21:77:D4 | dead since ~2026-09 (operator, 2026-09-27); not part of the fleet | unknown | not DFU'd (dead) | none |
| Pendant | EB:D8:FA:1D:DF:0F | 3.0.21 (relay health_snapshot, 2026-09-27 01:06 AM ET) | most likely 2026-09-21 (last app DFU); not provable remotely | 3.0.22 (relay health_snapshot 03:44:08, runner-verified 03:44:19 AM ET, 2026-09-27) | voice-gateway `data/dfu/ce7febc796b5c8e5` complete (app core, 250496 B, signed sha256 b0bae1df..., 03:43:04-03:43:27 AM ET) |

Net core: never updated OTA by this project (see "Network core" below). Whatever
network-core image the pendant shipped or was last flashed with over J-Link is still running.

### F1 DFU run (2026-09-27)

- The fleet is one pendant. The operator confirmed C2:F5:BE:21:77:D4 has been dead since ~2026-09. It stays in the
  relay and gateway MAC lists as leftover config, since it may be recoverable over J-Link.
- The DFU of EB:D8:FA:1D:DF:0F was started on operator instruction at 03:30 AM ET. The -85 dBm / 60 s link gate was
  relaxed to -100 dBm / one snapshot interval, and it passed at -97 dBm. Every other pre-check held inside the phone
  deploy lock: target MAC connected, 3.0.21 running, `dfu_state=idle`, snapshot age <= 45 s, same relay session as
  the gate, battery 44 %. RSSI immediately before the upload was -97..-100 dBm. The DFU path records no RSSI.
- Upload 03:43:04-03:43:27 AM ET; gateway record `ce7febc796b5c8e5` `complete` (uploaded, confirmed, reset). The
  signed sha256 matches the 3.0.22 row above. The relay reported DIS `3.0.22` at 03:44:08 AM ET, and the runner
  verified the phone's GATT peer at 03:44:19 AM ET.
- 30-min soak, 03:44-04:14 AM ET: 77 snapshots, connected 57 %, 3 drops and 3 reconnects. The third reconnect took
  7.5 min, with failed attempts at 04:07-04:08 and 04:12. The link is unbonded (A3's on-device `bonded=false`), so these are not
  bonded reconnects. The final snapshot at 04:14 AM ET (lane poll) still reported 3.0.22. Per-reconnect DIS reads are not in the
  gateway journal. RSSI was -105..-96 dBm. The decline and three link drops began before the upload (-88 at 03:27 ->
  -100 at 03:41 AM ET), so they are not attributable to 3.0.22; phone/pendant placement is suspected, not proven.
  0 gateway tracebacks.
- Audio on 3.0.22: the gateway frame counter rose to about 3100 at 04:24-04:26 AM ET and to 141 at 04:34 AM ET. That
  second figure is an absolute count after a gateway restart at 04:30 reset the counter. No utterances resulted.
  Both bursts started within seconds of a BLE reconnect. `transport.c` has no connect -> mic-wake path (the wake is
  the AAD GPIO interrupt), so an acoustic wake is the likely trigger, but it is not identified. Zero frames between
  bursts is consistent with the AAD 10 s hold (`mic.c` `aad_track_silence`, `CONFIG_OMI_VAD_HOLD_MS=10000`). There is
  no ground truth that the room was silent.
- Limitations: no speech happened during or after the soak, so the first transcript on 3.0.22 is still pending.
  Frames flowing prove the mic and notify path are alive, not speech quality. The heartbeat-after-bonded-reconnect
  proof (see "Heartbeat after a bonded reconnect (F1 fix)" below) is still owed and has not been shown anywhere yet. A3 later observed heartbeats after
  unbonded reconnects with an explicit re-subscribe. DFU success does not prove link quality.

### 3.0.23 DFU (2026-10-06)

- EB:D8:FA:1D:DF:0F now runs 3.0.23 (see "PHY policy (3.0.23)"). Started at 05:12:58 AM ET in an operator
  idle window (no speech since 04:55, mic in AAD sleep) at -94 dBm, battery 41 %, `dfu_state=idle`, under a
  10-minute gateway `pendant` maintenance lease. The pre-DFU consult said not to flash while the operator was
  actively using the pendant.
- `deploy_dfu.sh dfu_images/3.0.23/app_3.0.23_zephyr.signed.bin`: image hash `1c63ed69...` and RSA-PSS
  verified, gateway record `b0025d79bce3412f` `complete` (upload 05:12:59-05:13:15, reset 05:13:15).
- Relay `ble.connected` at 05:13:38 AM ET reported `fw_version` 3.0.23. `ble.link_params` reported
  `tx_phy`/`rx_phy` 1M on that connection, and audio streamed at 05:13:42. Voice was down for about 27 s.
  The first snapshot after boot read battery 100 %; the next ones read 42-43 %.
- No reconnect happened in the first 5 minutes, so "1M on every reconnect" is still owed. It needs a soak
  over the nightly drop rate, compared with the per-band table in "PHY policy (3.0.23)".

## Builds

All builds: NCS v2.9.0, toolchain `b77d8c1312`, sysbuild, board `omi/nrf5340/cpuapp`,
MCUboot key `omi/firmware/bootloader/mcuboot/root-rsa-2048.pem` (RSA-2048, RSA-PSS), MCUboot
image version 0.0.0+0 for every build.

| Version | Source | App unsigned `zephyr.bin` sha256 | App MCUboot image hash (SHA-256 TLV) | Deployed signed .bin sha256 | Partition layout |
|---|---|---|---|---|---|
| 3.0.23 | fix/auto-phy-1m (`CONFIG_BT_AUTO_PHY_UPDATE=n`, DIS bump only) | 3dfa07641822c192ebfe99440952c2ae4903132ba88f8382ee9d35c5fe8402aa | 1c63ed69ae23398d5586050fac9ee15a14d1eaff69d92ae0bc49c200872b6506 | 8c32100e59b984c5bca86c3fe33bf0044e19b153360748266eb06a11d6d0c3ba (EB:D8, 2026-10-06, gateway record `b0025d79bce3412f`; retained in `dfu_images/3.0.23/`) | A (pinned) |
| 3.0.22 | ws/F1-fleet-dfu (see git log) | 4b192c2f172c49c58e7e8e22ab595fee0684e883a475c114cb93b3a0eed87492 | 5b9b276cc504cd58775d6782cf596ee7246b49f44c631949169fadd88f3ea2a5 | b0bae1df7f2672b5b07ad88486161e2c627816abcc240c84e19c3e99d528e542 | A (pinned) |
| 3.0.21 (09-21) | e7de9bde44 | 6bb9a8db16b5f0bf5ab1bdee458f4a740e28ba5acdd794ce729ce676ace37c6d (reproduced byte-for-byte) | 3f6aaa68267a189e58af8c2b7aea7e2dda8eb844d5e2b31ee8366a3d3046a24c | 1eebeed92d618bac48fe6c40216dcd5531e3e022f66b371a26ca1e1940d825b0 | A |
| 3.0.21 (09-14) | unknown | -- | e2321211ce509877ac6b76d2e0dbd145fcfde416905872db4ba728691bd62c0e | db6a9c4e62d11879c179f8aea2fd9f5ee36be59e4a05547e00fba44c3db35ae7 | B |
| 3.0.21 (09-12) | unknown | -- | a489363a29d22619d397992962523da1f65728ccb7ba612e71f91e9b641d6bfc | 4fa73422ff3d2841735823564a5878102af854b3dd3cd6a099fce10cb4e86324 | A |

Network core (`ipc_radio/zephyr/zephyr.bin`, unsigned) is identical for 3.0.21 (09-21) and
3.0.22: a39b873816811699abe114a3af2ff32a52955b3b83049b6bebae288b36d0b227. F1 therefore
updates the app core only.

Signed `.bin` files differ on every signing because RSA-PSS uses a random salt. Compare the
unsigned `zephyr.bin` or the MCUboot image hash TLV (`./deploy_dfu.sh --dry-run <image>` prints it).

### Reproducibility (F1 evidence)

- Two pristine builds of 3.0.22 from the same commit: identical unsigned app and net images,
  identical image hash TLV.
- A pristine rebuild of e7de9bde44 with the pinned layout reproduces the deployed 09-21 app image
  byte-for-byte, from a different source path. So the build is path-independent and the deployed
  09-21 image is exactly e7de9bde44.
- The only differences between 3.0.21 (09-21) and 3.0.22 are the `transport.c` functions changed
  by 6b80a845bb, ddd5827722, and the F1 heartbeat re-arm fix (`restore_telemetry_ccc`,
  `_security_changed`, `_transport_connected`, heartbeat uptime math) and the DIS string.

### Known issue (accepted)

The audio-active check uses 32-bit unsigned uptime math. It is correct across the 49.7-day wrap,
but it aliases an audio timestamp exactly one full period old: right after the wrap, if no audio
was ever sent (`last_audio_tx_uptime_ms == 0`), telemetry reports AUDIO_ACTIVE for up to 1.5 s.
That is a bounded telemetry flag error, not a link or safety fault.

### Heartbeat after a bonded reconnect (F1 fix)

For a bonded peer, Zephyr restores the stored telemetry CCC inside `bt_gatt_connected()`, before
the app's `connected` callback. That `cfg_changed` call sets `telemetry_subscribed` and arms the
1 s heartbeat. BT RX runs on its own thread (`CONFIG_BT_RECV_WORKQ_BT=y`), so the heartbeat fires
on the system workqueue while `_transport_connected()` is still in its 1.3 s of sleeps with
`is_connected == false`, and it stops rescheduling. As committed in 6b80a845bb,
`restore_telemetry_ccc()` returned early because the flag was already set, so the heartbeat
stayed dead for the whole connection. 3.0.22 re-arms it whenever the peer is subscribed. At DFU time the
relay (v2.2.0) did not subscribe to 19B10004. A3's build (BUILD_ID 1790499931352) does subscribe, but its link is
unbonded (`bonded=false`): it re-subscribes explicitly on every connection, so the bonded CCC-restore path has not
run. This fix has NOT been proven on target. The bonded-reconnect heartbeat proof is still owed for A3's closure.

Build command (from `omi/firmware/v2.9.0`, after `cp omi.conf prj.conf` in the app dir):

```
nrfutil toolchain-manager launch --ncs-version v2.9.0 -- west build -d <dir> \
  -b omi/nrf5340/cpuapp <repo>/omi/firmware/omi --sysbuild --pristine always \
  -- -DBOARD_ROOT=<repo>/omi/firmware
```

## Partition layout

Without `pm_static.yml` the partition manager placed `settings_storage` and `littlefs_storage`
differently from build to build with identical Kconfig:

| Layout | settings_storage | littlefs_storage | EMPTY_0 | Builds |
|---|---|---|---|---|
| A | 0xfc000-0xfe000 | 0xf6000-0xfc000 | 0xfe000-0x100000 | 07-31 06:20 J-Link, 09-12, 09-21 |
| B | 0xf8000-0xfa000 | 0xfa000-0x100000 | none | 07-31 06:07 J-Link, 09-14, unpinned rebuilds |

A DFU that switches layout moves the app's settings area (the settings subsystem on NVS: dim
ratio, mic gain, RTC timestamp and epoch, IMU time base; see `src/settings.c`), so those values
reset once. The `littlefs_storage` partition moves too, but no compiled source mounts a
filesystem: littlefs is enabled in Kconfig and never mounted, the SD card is driven as a raw
sector ring through `disk_access_*` in `src/sd_card.c`, and the ext2 code in `src/lib/evt/sd.c`
is not in the build. So the NVS settings are the only persistent app data affected. Bluetooth bonds and
CCC state are not persisted (`CONFIG_BT_SETTINGS` is off), so they live in RAM and do not depend
on either. `omi/firmware/omi/pm_static.yml` now freezes layout A, the one the most recent
DFU installed. A pendant still on a layout-B build (for example the 09-14 image) switches to A
once when it takes 3.0.22.

## PHY policy (3.0.23)

The link is meant to run on the 1M PHY (about 3 dB better sensitivity than 2M; 16 kbps Opus
does not need 2M). The relay requests 1M in `initialize()`, and `update_phy()` in `transport.c`
requests 1M 300 ms after connect. The net-core `CONFIG_BT_CTLR_PHY_2M=n` never ran (see
"Network core"), so the factory controller still supports 2M. Up to 3.0.22 the app core also had
`CONFIG_BT_AUTO_PHY_UPDATE=y`. With that set, the Zephyr host's
`perform_auto_initiated_procedures` requests 2M on every connection, racing the 1M requests.
When the pendant's last preference is 2M-only, the phone's 1M request has no common PHY, so the
link stays on 2M.

Relay telemetry through 2026-10-06 (`diagnostics.db`): 168 of 249 connect sessions ran on 2M.
Grouped by RSSI band, link drops per connected hour on 1M vs 2M were:

| RSSI band | 1M | 2M |
|---|---|---|
| better than -85 dBm | 0.28 | 0.51 |
| -85 to -90 dBm | 0.13 | 0.53 |
| -90 to -95 dBm | 0.57 | 1.19 |
| -95 dBm or worse | 1.86 | 4.67 |

The operator-visible outage on 2026-10-06 at 04:40-04:41 AM ET was in the -95 dBm-or-worse band.
3.0.23 turns auto PHY update off. In the 3.0.23 image `bt_le_set_phy` is called only from
`bt_conn_le_phy_update`; in 3.0.22 it was also called from `perform_auto_initiated_procedures`.
`phy_policy_test.sh` guards both the config and the retained release image. Apart from the
signing-key path, the app `.config` differs from 3.0.22 only in `AUTO_PHY_UPDATE` and the DIS
string. The partitions and the net-core image are identical, and two pristine builds produced
the same unsigned app image.

After the DFU (see "3.0.23 DFU"), the relay reported DIS `3.0.23` and 1M on the first connection.
Still owed: `ble.link_params` showing `tx_phy`/`rx_phy` = 1M on every reconnect over a soak. If 2M still appears, the phone side is
also starting PHY updates. The pending D-3803 `transport.c` refcount fixes were kept out on
purpose: the update cannot be undone over the air if it breaks Bluetooth, so this image changes
as little as possible.

## Link policy (3.0.24)

Every pendant drop is a supervision timeout (HCI reason 8) at the edge of sensitivity, and a drop costs about a minute
of recovery (voice-gateway `docs/ble_link_diagnosis.md`). Up to 3.0.23 the link ran a 4-5 s supervision timeout:
`update_conn_params()` hard-coded 400 and the relay's `requestConnectionPriority(HIGH)` (5 s) sometimes landed last.
3.0.24 (app core only, built 2026-12-07 with NCS v2.9.0, `dfu_images/3.0.24/`, signed sha256 in `SHA256SUMS`) changes:

- Supervision timeout 20 s: `CONFIG_BT_PERIPHERAL_PREF_TIMEOUT=2000` is the one source for the GAP PPCP value,
  `update_conn_params()` and the re-assert (no second literal).
- Re-assert: when a parameter update leaves the timeout below target or the interval above the preferred maximum,
  a debounced (2 s) system-workqueue job re-requests the preferred parameters, at most 4 times per connection. The
  pure decisions live in `src/lib/core/link_policy.h`. Relay 2.11.1 requests HIGH priority only for firmware below
  3.0.24 (or an unread DIS string), so the phone no longer overwrites the pendant's request.
- TX power, read-only: 8 s after connect, HCI Read Transmit Power Level and the Zephyr VS Read TX Power (answers only
  when the net core has dynamic TX power control). No TX power write in this image.
- Telemetry v2 (20 bytes): byte 18 is the connection TX power in dBm (int8, 127 = unknown), byte 19 the radio flags
  (bit0 TX power read, bit1 dynamic control live, bit3 link safe mode, bit4 supervision at target, bit5 strike save
  failed; 3.0.25: the last strike save failed). v1 parsers read the 18-byte prefix.
- Boot-strike link safe mode (no J-Link is attached, and MCUboot cannot revert): every boot of this image counts a
  strike (settings key `omi/link_strikes`, tagged with the DIS string) that 5 minutes of uptime clears. After 3 boots
  that each ended within 5 minutes, that boot runs the 3.0.23 link behaviour (4 s, the old re-request rule, no TX power
  read) and reports bit3; the choice is latched at boot. A safe-mode boot that lasts 5 minutes leaves 2 strikes, so the
  next boot tries the link policy once more, and one more short boot returns to safe mode. Short power cycles and
  brown-outs count too, so bit3 can also mean three quick restarts (it then costs one boot, not the image's life). A
  failed strike save sets bit5 (safe mode cannot engage while saves fail). Limits: the 5 minutes run from boot, not from
  a connection, so a crash on a connection that starts later is not counted; a crash before `transport_start()` or in
  code both modes share is not mitigated.
- The two link-policy works (re-assert, TX power read) act on their own connection reference, taken at connect; disconnect
  cancels them and waits for a running handler before dropping it, so a handler never touches a released connection or a
  newer peer. The older MTU-recheck and heartbeat works still read `current_connection` (unchanged).

Guards: `./link_policy_test.sh --release dfu_images/3.0.24` (host-compiled policy unit test, Kconfig/source agreement,
retained image checks) and `RELEASE_DIR=dfu_images/3.0.24 ./phy_policy_test.sh`.

DFU of EB:D8: 2026-12-07 8:41:03 to 8:41:20 PM ET (`deploy_dfu.sh`, gateway deploy `8011f8ae96c02a66`, app image only).
Reconnected 8:41:39 PM ET on fw 3.0.24: interval 12 (15 ms), latency 0, supervision 2000 (20 s), radio flags 19 (TX
power read, dynamic control live, supervision at target; no safe mode), TX power +3 dBm.

## Link policy (3.0.25)

3.0.25 (app core only, built 2026-12-08 with NCS v2.9.0, `dfu_images/3.0.25/`) closes the four low review findings
of 3.0.24. Normal-mode connection parameters and the GATT database are unchanged (`.config` differs from 3.0.24 only in
the DIS string, `CONFIG_BT_GATT_AUTHORIZATION_CUSTOM=y` and the build-tree path of the same MCUboot signing key).

- GAP PPCP in safe mode: Zephyr compiles PPCP from `CONFIG_BT_PERIPHERAL_PREF_*` (20 s) into a const GAP service
  (NCS `gatt.c` `read_ppcp`), so no image can change it per boot without an SDK patch. A safe-mode boot registers a
  GATT read-authorization callback that refuses reads of the PPCP value (ATT error 0x08), so safe mode never states
  20 s; its 4 s request is the only parameter set it asks for. A normal boot registers nothing. The relay never reads
  PPCP. A phone with a cached GATT database keeps the value it read earlier.
- Strike record: the 17-byte 3.0.24 layout (16-byte DIS tag, then the count) is a stable prefix that later layouts may
  only extend, and every record at least that long is read by it. A record that exists but cannot be read (shorter, or
  its read fails) counts 2 strikes, never 0: the guard stays armed and one more short boot engages safe mode when that
  boot's save succeeds; a 5-minute boot rewrites it when its save succeeds. The settings handler no longer returns an error for it. Not detected: a record whose bytes
  are corrupted at an intact length (a corrupted tag reads as another image, 0 strikes).
- Failed re-assert: a rejection by the phone already comes back through `le_param_updated` with the old values and
  re-enters the re-assert (NCS `hci_core.c` `le_conn_update_complete`). A local send error (a procedure in progress,
  no buffer) had no callback; the re-assert now retries it after 2 s, within the same 4 sends per connection. Not
  retried: a local failure of the host's own deferred request 5 s after connect, or an L2CAP request never answered.
- bit5 now means the last strike save failed (the saved count is stale): every save sets it from its own result, so a
  later save that works clears it.

Guards: `./link_policy_test.sh --release dfu_images/3.0.25` and `RELEASE_DIR=dfu_images/3.0.25 ./phy_policy_test.sh`.

## Network core

The phone relay DFU sends one image, which MCUmgr treats as image 0 (app core). With
`NRF53_MULTI_IMAGE_UPDATE=y` the network core is image 1, and MCUboot
(`MCUBOOT_VERIFY_IMG_ADDRESS=y`) erases an image-0 candidate whose reset vector is outside the
app slot. The 2026-09-21 network-core deploy (gateway record `e775246002e1c9a1`, state
`complete`) was erased that way, so the Phase 1 network-core change (TX power +3 dBm in
`sysbuild/ipc_radio.conf`) has never run on the pendant (nor on the retired C2:F5).

A network-core update also has to pass the network-core bootloader (b0n) signature check.
`SB_CONFIG_SECURE_BOOT_SIGNING_KEY_FILE` is unset, so every pristine build generates a new b0n key
(provisioned key hash in the build's `merged_CPUNET.hex`: 09-12 `b7d45a15...`, 09-21
`cd7afd7e...`; factory 3.0.8 kit `bbb0e71c...`). The pendant most likely carries the factory hash,
for which no private key is held here. b0n validates before it copies, so a mismatched image is
rejected without touching the running network core.

`deploy_dfu.sh` refuses network-core images. Network-core OTA needs relay image-1 support and a
resolved b0n key first (follow-up task under epic D-3790, input to the M1 radio decision).

## Rollback

MCUboot runs overwrite-only with no revert. Every image is version 0.0.0+0, so downgrade
prevention allows re-flashing an older app image, but only while the pendant still has a working
BLE link to the relay. Retained app images (untracked, `dfu_images/rollback/`; also in the
voice-gateway `data/dfu/` spool):

| Image | For |
|---|---|
| `app_3.0.21_20260921_34364c34.signed.bin` | layout A devices (09-21 build) |
| `app_3.0.21_20260914_4e8ecf3c.signed.bin` | layout B devices (09-14 build) |
| `app_3.0.21_20260912_4709812a.signed.bin` | layout A devices (09-12 build) |

The 3.0.22 release artifacts (signed, unsigned, ELF, partitions.yml) are in `dfu_images/3.0.22/`.
