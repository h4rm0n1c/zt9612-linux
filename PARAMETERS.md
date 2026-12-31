# Module parameters and debug interfaces

## Module parameters

Each parameter falls back to a simpler, earlier behaviour. The defaults are the normal behaviour. All parameters can be read in `/sys/module/zt9612/parameters/`. A change takes effect at the next use (beacon enable, frame, scan, key), not retroactively. Setting them at load time is simplest. See [zt9612.conf](zt9612.conf).

| Parameter | Default | Meaning |
|---|---|---|
| `fw_bcn` | 1 | **1**: when an AP interface enables beaconing, the driver sends SET_IDLE 0 and SCAN_STATE (0x0104) 0, then pushes the beacon template whenever mac80211 changes it. The firmware transmits the beacons on its own TBTT. With two APs, the host sends the second one's, about 1 ms after the first, because the firmware's own never reaches the air. **0**: the host sends each beacon as a management frame from an hrtimer. This mode serves one AP. |
| `ack_rep` | 1 | Give frames sent outside an A-MPDU a host id, so that the firmware reports their ACK status (0x0211). In a BA session, one data frame per 100 ms and each EAPOL frame is sent outside the A-MPDU to get a report; after two failures in a row, aggregated frames count as failed until one succeeds. With 0, frames are reported at USB completion, without ACK information. |
| `survey` | 1 | Keep the firmware's per-channel survey reports (0x020c: noise, time on channel, CCA busy time) for `iw survey dump` and hostapd ACS. With 0, there is no survey. |
| `hw_gcmp` | 1 | Hand GCMP-128, GCMP-256 and CCMP-256 keys to the firmware (KEY_ADD codes 6/7/8). If the firmware refuses a key (this MAC refuses GCMP), mac80211 encrypts in software. With 0, those ciphers always use software. |
| `rx_urbs` | 384 | Bulk-IN reads kept in flight, 8 to 384, set at load time. The vendor driver posts one read per RX buffer, 384 of them. The firmware stops receiving, ACKs included, while fewer than 4 reads are free. Each read holds a 16 KB buffer, so 384 reads take about 6 MB per adapter; a smaller board can use, for example, `rx_urbs=64`. |
| `fw_fix` | 1 | Set at load time. In some starts the vendor firmware's baseband reset now and then leaves the receive path dead during calibration, and the firmware takes the zero reading for the best result. The driver adds a check to the image it downloads (258 bytes in unused space, one jump and three changed calls): a zero reading is repeated after another reset, and the RC search uses the median of nine measurements. It also empties the queue in which the chip keeps received block ACKs, needed for block ACK requests (22 bytes more, one changed call). Only the firmware version with the known checksum is changed; the file on disk never is. **0**: load the image unchanged. |
| `cal_retry` | 2 | 0 to 5, set at load time. The firmware calibrates the radio once, at start-up, and does not report failures. The driver reads the results and repeats the calibration when one failed, up to this many times. Each repeat adds about 7 s to the start-up. In a start with many dead readings it repeats the calibration with more readings for each value, which takes about 17 s. If it still fails, the adapter is used as it is and a warning is logged. **0**: check only. |
| `rx_retry` | 3 | 0 to 10, set at load time. In some starts the receiver is dead now and then when the firmware switches it on. The driver tries it 40 times at start-up and restarts the adapter if that happens, up to this many times in a row, about 22 s each. The adapter then returns in CD-ROM mode, so it needs the udev setup (`scripts/setup-mode-switch.sh`) or another manual switch. 0 = never restart; the driver still resets a dead receiver whenever it finds one. |
| `msg_trace` | 0 | Diagnostics, writable at run time. **1**: log every firmware message the driver sends (`msg 0xNNNN len L: <bytes>`): the message id, length and first 16 parameter bytes. KEY_ADD (0x0024) logs only its first 4 bytes (interface, station, key index, key length), never the key. Heartbeats (0x05c2) are skipped. |

Example `/etc/modprobe.d/zt9612.conf`:

```
options zt9612 fw_bcn=1 ack_rep=1 survey=1 hw_gcmp=1
```

## debugfs (always built)

`/sys/kernel/debug/ieee80211/phyN/zt9612/` (one directory per adapter) holds read-only counters:

| File | Meaning |
|---|---|
| `tx_frames`, `txq_wakes` | Frames sent on the synchronous single-frame path, `wake_tx_queue` calls |
| `txe_xfers`, `txe_units`, `txe_multi`, `txe_err` | TX engine USB transfers, frames, multi-frame transfers, errors |
| `ackrep_cnt`, `bcn_cnt`, `bcnloss_cnt` | ACK reports, beacon frames / templates sent by the host, connection-loss indications |
| `rx_multi`, `rx_t0000` ... `rx_tother`, `rx_tlast` | RX transfers by WLAN type |
| `rx_pending`, `rx_urb_err`, `rx_resub_fail`, `rx_last_status` | Bulk-IN reads in flight now, reads completed with an error, failed resubmits (each leaves one read fewer in flight), the last error status |
| `rx_v_drop_fcs`, `_decr`, `_unenc`, `_type` | RX frames dropped by FCS, decrypt error, clear-but-protected, unknown cipher |
| `ipc_hist` | Count per device-to-host message id (task << 8 \| index). Write anything to clear it. |

## Debug build (`make DEBUG=1`)

These interfaces send raw bytes to the firmware or change what it accepts. A malformed message is a fatal firmware assert, and the adapter drops back to disc mode. For that reason they are only built with `make -C driver DEBUG=1` (`-DZT9612_DEBUG`).

The driver refuses, on every path including these, the messages that write eFuse (one-time programmable, so permanent): WR_LOGIC_EFUSE 0x0484, WR_PHYSICAL_EFUSE 0x0488, EFUSE_SET 0x048c, and WR_WIFI_REG 0x0442 / WR_WIFI_MEM 0x044a into the eFuse controller (0x2000c000..0x2000cfff). It also refuses every RRM_CFG_RATE_INFO 0x0500 except one station's own rate, and FORCE_IDLE 0x0300, which leave the firmware unusable until a power cycle. The write returns `-EPERM`.

| Interface | Meaning |
|---|---|
| `/dev/zt9612-N` `write()` | A complete `WLAN` frame (`"WLAN" + u16 hlen + u16 type + payload`) is sent as is to EP8 (control) |
| `/dev/zt9612-N` `read()` / `poll()` | One complete device frame from the RX fifo. The command waiters read the same fifo. |
| ioctl `ZT_IOC_TXRAW` | A complete `WLAN` frame is sent to the TX endpoint (EP5). Unlike debugfs, it also works under `lockdown=integrity`. |
| debugfs `tx_raw` | The same as `ZT_IOC_TXRAW`, by `write()` |
| debugfs `vmsg` | `"<id hex> <payload hex>"` sends one control message and logs the confirm |
| debugfs `rx_filter_or` | Extra NXMAC filter bits ORed into every MM_SET_FILTER |
| debugfs `desc_dump` | Hex-dump the next N RX descriptors |
| debugfs `bcn_kick` | Push one beacon now |

`scripts/zt9612-devtest.py` uses `/dev/zt9612-N` (one node per adapter, numbered from 0 in probe order; `/sys/class/misc/zt9612-N/device` links to the USB interface; pick one with `--dev`), so it needs a debug build.

Loading any out-of-tree module taints the kernel with `O`, and an unsigned one adds `E`. Both are expected.
