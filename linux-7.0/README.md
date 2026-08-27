# DaynaPORT SCSI/Link — Linux 7.x driver

The **Linux 7.x** build of the DaynaPORT SCSI/Link Ethernet driver. Builds
out-of-tree as a loadable module (`scsilink.ko`) via kbuild against a configured
7.x kernel tree. See the [project README](../README.md) for the overview and the
shared protocol constants + RX parser in [`lib/`](../lib).

Tested on x86-64 (AMD A10-7700K) / Adaptec AHA-2940UW / ZuluSCSI Blaster with FW v2026.06.12,
on kernel 7.0.12 (Fedora 44).

## Install

Download the latest release tarball from the [releases](https://github.com/jflitton/daynaport-scsilink-linux-driver/releases) page or clone this repo.

Needs the running kernel's configured build tree — on most distros the
`kernel-devel` / `linux-headers` package, symlinked at
`/lib/modules/$(uname -r)/build` — plus `gcc` and `make`. As root:

```sh
./install.sh                      # build, modules_install, depmod, boot autoload
KDIR=/path/to/linux ./install.sh  # ...or build against another kernel tree
```

`install.sh` builds `scsilink.ko`, installs it under
`/lib/modules/$(uname -r)/updates/`, runs `depmod`, and writes
`/etc/modules-load.d/scsilink.conf` so it loads at boot. The module also carries
`MODULE_ALIAS_SCSI_DEVICE(TYPE_PROCESSOR)`, so udev autoloads it when the adapter
is enumerated.

For capture work, the tree also builds `scsilink_diag.ko` — the *same driver
source* compiled with the Dayna trace permanently on (bits 2+4, see
[Diagnostics](#diagnostics)). Install it with:

```sh
./install.sh --diag
```

That writes `/etc/modules-load.d/scsilink_diag.conf` so the diagnostic module
loads at boot instead of the normal one.

Or run the steps by hand:

```sh
make                  # build scsilink.ko against /lib/modules/`uname -r`/build
make KDIR=/usr/src/linux   # ...or against another kernel tree
make install          # modules_install + depmod (as root)
modprobe scsilink     # load now
```

Then bring the interface up as you would any NIC.

For a light wrapper that loads either variant and leaves the tracing to your
usual `dmesg`/`journalctl` capture, use:

```sh
./scsilink-trace.sh --diag   # or --normal
```

> **Secure Boot:** `make install` tries to sign the module with the kernel's
> signing key, which the distro `kernel-devel` package does not ship — so you'll
> see a harmless `sign-file: ... signing_key.pem: No such file` and the module is
> left *unsigned*. That only matters if Secure Boot enforces module signatures:
> either disable Secure Boot, or enroll your own MOK key and sign with it. With
> Secure Boot off, the unsigned module loads normally.

## Performance Tuning

The knobs below tune the RX poll cadence, READ request size, and TX/RX arbitration
(see [How it works](../README.md#how-it-works) for the device behavior they tune).
On 7.x they are all **writable at runtime** as well as settable at load — the poll
loop re-reads them live each cycle:

```sh
modprobe scsilink poll_ms=80 poll0_ms=20 fast_hold=16 rx_req_len=4096 rx_req_len_native=16384 tx_burst=16   # at load (defaults shown)
echo 5 > /sys/module/scsilink/parameters/poll0_ms       # live; takes effect next poll
```

| Param               | Meaning                                                          |
|---------------------|------------------------------------------------------------------|
| `poll_ms`           | idle interval — between empty READs when no data is waiting (ms)  |
| `poll0_ms`          | fast interval — between empty READs during the post-activity hold (ms) |
| `fast_hold`         | empty polls to stay at the fast rate before relaxing to idle      |
| `rx_req_len`        | **USB-bridge** path: bytes requested per READ.  The tinyusb MSC endpoint caps transfers at 512 B, so this stays small (default 4096). |
| `rx_req_len_native` | **Native-SCSI** path: bytes requested per READ.  BlueSCSI packs as many frames as fit, so 16384 packs ~10 frames/READ and cuts round-trips ~5x (default 16384). |
| `tx_burst`          | max frames to send before yielding to one RX poll (1–16)         |
| `debug`             | trace bitmask: 1=RX read stats, 2=Dayna trace, 4=per-command CDB/result trace (0=off, the default) |

Both `rx_req_len` and `rx_req_len_native` are clamped to [2048, 16384].  On a native
SCSI link, `rx_req_len_native` is the throughput lever (with the BlueSCSI-side
blind-mode batch change); the USB-bridge `rx_req_len` is deliberately left small
because a large allocation is pure waste behind the 512-byte endpoint.

Measured on a native LSI53C1030 (Fusion-MPT SPI) HBA driving a BlueSCSI Ultra as a
DaynaPORT target: ~5.1 Mbit/s down / ~4.6 Mbit/s up, with zero loss, once
`rx_req_len_native=16384` (packs ~8-10 frames/READ) and the native fast-skip are in
place.  That figure is queue-fill limited (WiFi ingress into the adapter's 20-frame
inbound queue), not polling limited — both the fast small-batch and slow large-batch
regimes land at ~5 Mbit/s.  On a classic polled Mac/old-Pipe path the defaults are
near-optimal; the knobs are mainly for characterization or much slower hosts.

## Diagnostics

The driver's logging is behind one global knob, the `debug` module parameter —
writable at load and live via `/sys/module/scsilink/parameters/debug`:

| Bits | Meaning                                                                 |
|------|-------------------------------------------------------------------------|
| `1`  | per-READ RX stats: yield + rate every 256 READs (poll-cadence field diagnostic) |
| `2`  | Dayna trace: probe ENABLE/STATS CDB+result+MAC lines, enable-retry lines, and one-shot fault breadcrumbs after a failed `0x0e` enable (first transport error, first RX poll / first RX parse error with the raw bad header, first xmit, first TX timeout, first multi-chunk reassembled frame) |
| `4`  | full per-command CDB/result trace for the DaynaPORT opcodes 0x08/0x09/0x0A/0x0E — noisy; for deep protocol capture |

```sh
modprobe scsilink debug=3             # Dayna trace + RX read stats
echo 2 > /sys/module/scsilink/parameters/debug   # live: Dayna trace only
```

The one-shot breadcrumbs fire only after a failed enable and reset on each probe,
so a quiet healthy link logs nothing extra even with `debug=2`.

`scsilink_diag.ko` is the same source built with bits 2+4 forced on — for
captures where you want the trace without remembering the knob:

```sh
./scsilink-trace.sh --diag    # loads scsilink_diag.ko (trace forced on)
./scsilink-trace.sh --normal  # loads scsilink.ko
```

## USB bridge (chunked) mode

Behind a USB SCSI bridge (usb-storage — e.g. BlueSCSI's DaynaPORT bridge target),
every SCSI transfer is capped at the bridge's MSC endpoint buffer (512 bytes on
BlueSCSI), so a full-size Ethernet frame cannot fit in one READ(6)/WRITE(6). The
driver detects the USB path at probe and switches to a chunked protocol:

- **RX**: the bridge serves one frame record per READ(6) and splits large frames
  across up to three back-to-back READs, which the driver reassembles. Each
  record is a 6-byte header — 2-byte payload length (including the trailing
  4-byte FCS) plus a flag field — with bit `0x20` set on every chunk except the
  last.
- **TX**: the driver splits each (padded) frame into chunks of at most 506 bytes,
  marking every chunk except the last with flag `0x20`; the bridge reassembles
  and transmits when the flag-clear chunk arrives. A mid-chain failure is
  aborted with a zero-length WRITE(6).
- **Native SCSI is unaffected**: a real DaynaPORT, or an emulator behind a PCI
  SCSI HBA, has no 512-byte transfer cap, so it keeps the classic multi-frame
  batched protocol — no chunking, no reassembly.

Behind the bridge the RX poll skips its interval sleep entirely while the
fast/idle backoff holds the fast rate (at most `fast_hold` polls after the last
to-us frame), so inter-frame gaps cost one synchronous READ instead of a
`poll0_ms` sleep — the difference between ~0.5 Mbit/s and SCSI-bound throughput.
The loop relaxes back to the idle interval (`poll_ms`) once the link goes quiet.

Verify the mode with `debug=2`: the probe line reads
`DaynaPORT SCSI/Link, MAC ..., USB bridge (chunked RX/TX)`, and the first
frame larger than 506 bytes logs `first multi-chunk frame: N READ(6) chunks,
... bytes`.

## Files

| File         | Purpose                                               |
|--------------|-------------------------------------------------------|
| `scsilink.c` | the driver (`#include`s the shared `lib/daynaport.h`) |
| `Makefile`   | out-of-tree kbuild module (`obj-m`, `-I../lib`)       |
| `install.sh` | build + install + optional boot wiring                |
| `CHANGES`    | release history                                       |

## License

Copyright (C) 2026 Jeff Flitton <jeff@flitton.dev>. GPL v2 — see
[`COPYING`](../COPYING).
