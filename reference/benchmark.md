# USB bridge (chunked) mode benchmark runbook

Goal: measure the DaynaPORT-over-USB-bridge throughput before and after the
Phase-4 poll-loop change (skipping the interval sleep while fast), and confirm
chunked RX/TX is actually exercised.

## Setup

- Host running the 7.0 driver (`linux-7.0/`), built against a local kernel tree.
- DaynaPORT configured as bridge target on a BlueSCSI v2 (config mode
  `[DaynaPort]`), attached via USB storage to the host.
- Second machine on the LAN as the peer (or the BlueSCSI host running iperf3).
- Insmod the driver in bridge mode with diagnostics on:

  ```sh
  sudo modprobe scsilink usb_bridge=1 debug=3 tx_burst=16
  ```

  (`usb_bridge=1` forces the chunked protocol; `debug=3` = bits 1+2:
  per-READ RX stats + Dayna trace, which includes the multi-chunk breadcrumb.)

  Verify the mode from dmesg:

  ```sh
  sudo dmesg | grep scsilink
  # expect: "DaynaPORT SCSI/Link, MAC ..., USB bridge (chunked RX/TX)"
  ```

## 1. Sanity / reachability

```sh
ip addr show          # note the scsilink interface name (e.g. ethN)
ping -c 5 <peer>
```

## 2. Chunking is real (RX reassembly breadcrumb)

The first frame larger than 506 bytes should log the reassembly breadcrumb:

```sh
sudo dmesg | grep -i chunk
# expect: "first multi-chunk frame: N READ(6) chunks, ... bytes"
```

## 3. Throughput (iperf3, bidirectional)

Run each direction for at least 30 s. Record client AND server output.

```sh
# peer (server):        iperf3 -s
# host (client, down):  iperf3 -c <peer> -t 30 -R
# host (client, up):    iperf3 -c <peer> -t 30
```

Record:
- `[ ID] Interval / Transfer / Bitrate` for RX and TX.
- The aggregate Mbit/s (expect a large jump from ~0.5 Mbit/s after Phase 4;
  ceiling should move to the SCSI/USB-bound rate).

## 4. Poll-cadence diagnostics (debug bit 1)

Every 256 READs the driver logs arrival vs pull-limited behaviour:

```sh
sudo dmesg | grep "dbg 256 reads"
# "dbg 256 reads/N ticks = M reads/s, E empty, F frames (X.XX per read)"
```

Interpretation:
- **Before Phase 4**: reads/s ~ 50 and mostly-empty reads between frames
  (E large) — each inter-frame gap cost a full `poll0_ms` sleep.
- **After Phase 4**: reads/s rises toward the device round-trip bound, empty
  reads shrink, and frames per read approaches the one-record-per-READ bridge
  limit (~0.9–1.0).
- The loop should relax back to `poll_ms` idle when the link goes quiet — check
  with a burst: run iperf, stop it, and confirm dmesg stops logging fast-rate
  polls within `fast_hold` polls.

## 5. CPU cost of the no-sleep fast window

The Phase-4 change busy-polls the device while `fast` holds.  Watch idle CPU
with an empty link:

```sh
top -d 1
# scsilink/<if> kthread should idle once fast_left drains (fast_hold polls)
```

Tuning: if the hold burns too much CPU on the real host, raise `poll0_ms` or
lower `fast_hold` (module params, runtime-writable on 7.0):

```sh
echo 16 > /sys/module/scsilink/parameters/fast_hold
```

## 6. Regression (native SCSI unaffected)

With a real DaynaPORT / PCI SCSI HBA (no `usb_bridge=1`), rerun step 3 and
confirm throughput is unchanged from pre-Phase-4 (the sleep-skip only engages
when `dp->usb_bridge` is set).

## Record sheet

| Run | Direction | Mbit/s | reads/s | empty/256 | frames/256 | notes |
|-----|-----------|--------|---------|-----------|------------|-------|
| pre-Phase4 down | | | | | | ~0.5 expected |
| post-Phase4 down | | | | | | |
| post-Phase4 up | | | | | | |
| native down | | | | | | regression |
