# DaynaPORT SCSI/Link — Linux 2.4.x driver

The **Linux 2.4.x** build of the DaynaPORT SCSI/Link Ethernet driver. Builds
out-of-tree as a loadable module (`scsilink.o`) against any 2.4.x kernel source.
See the [project README](../README.md) for the overview and the shared protocol
constants + RX parser in [`lib/`](../lib).

Tested on a Pentium III 600 / Symbios Logic 53c875J / ZuluSCSI Blaster with FW v2026.06.12,
on kernel 2.4.31 (Slackware 10.2).

## Install

Download the latest release tarball from the [releases](https://github.com/jflitton/daynaport-scsilink-linux-driver/releases) page or clone this repo.

Needs the target's configured kernel source and the gcc the kernel was built with
(Sarge: gcc 3.3, sometimes 2.95). On Debian, install the matching kernel headers
(`apt-get install kernel-headers-$(uname -r)`); the build defaults to
`/lib/modules/$(uname -r)/build`, falling back to `/usr/src/linux`. As root:

```sh
./install.sh          # build, install to /lib/modules/`uname -r`/net, depmod
```

`install.sh` adds `scsilink` to Debian's `/etc/modules` if it finds it (so it
loads at boot, before the network comes up); on other distros it prints how to
load at boot.

Or run the steps by hand:

```sh
make                                 # build against the running kernel's tree
make KERNEL=/usr/src/linux-2.4.27    # ...or against another kernel tree
make install                         # install + depmod
modprobe scsilink                    # load now (or: insmod scsilink.o)
```

Then bring the interface up as you would any NIC.

## Performance Tuning

The knobs below tune the RX poll cadence, READ request size, and TX/RX arbitration
(see [How it works](../README.md#how-it-works) for the device behavior they tune).
On 2.4 they are set at load time only — module parameters are not writable at
runtime:

```sh
insmod scsilink.o poll_ms=80 poll0_ms=20 fast_hold=16 rx_req_len=4096 rx_req_len_native=16384 tx_burst=16 usb_bridge=0   # defaults shown
```

| Param               | Meaning                                                          |
|---------------------|------------------------------------------------------------------|
| `poll_ms`           | idle interval — between empty READs when no data is waiting (ms)  |
| `poll0_ms`          | fast interval — between empty READs during the post-activity hold (ms) |
| `fast_hold`         | empty polls to stay at the fast rate before relaxing to idle      |
| `rx_req_len`        | **USB-bridge** path: bytes requested per READ (default 4096).  The tinyusb MSC endpoint caps transfers at 512 B, so a large value here is pure waste. |
| `rx_req_len_native` | **Native-SCSI** path: bytes requested per READ.  BlueSCSI in blind mode packs as many frames as fit, so 16384 packs ~10 max-size frames/READ and cuts SCSI round-trips ~5x (default 16384, 2048–16384). |
| `tx_burst`          | max frames to send before yielding to one RX poll (1–16)         |
| `usb_bridge`        | USB MSC bridge mode: chunked RX/TX for a 512-byte endpoint cap (0=off, the default) |
| `debug`             | log per-READ RX stats every 256 reads (0=off, the default)        |

**USB bridge mode (`usb_bridge=1`).** A USB-SCSI bridge (e.g. usb-storage
behind BlueSCSI's DaynaPORT bridge target) caps every SCSI transfer at its
endpoint buffer — 512 bytes on BlueSCSI — so a full-size Ethernet frame cannot
fit in one READ/WRITE. With `usb_bridge=1` the driver switches to the chunked
protocol: large frames are served and sent in ≤506-byte pieces (flagged in
`cdb[5]`, bit 0x20), reassembled on RX and split on TX, with a zero-length WRITE
aborting the bridge's partial reassembly on a mid-chain failure. Unlike the 7.x
build there is no device-model bus tree to auto-detect the USB path, so this is
a load-time parameter; the interface logs `USB bridge mode` on init when set.

Measured on my Pentium III test rig: 1 MByte/sec up and down. For this system,
the defaults are already near-optimal — the knobs are mainly for characterization
or much slower hosts.

## Files

| File         | Purpose                                                        |
|--------------|----------------------------------------------------------------|
| `scsilink.c` | the driver (`#include`s the shared `lib/daynaport.h`)          |
| `Makefile`   | out-of-tree module build (kernel-dir + MODVERSIONS autodetect) |
| `install.sh` | build + install + optional boot wiring                         |
| `CHANGES`    | release history                                                |

## License

Copyright (C) 2026 Jeff Flitton <jeff@flitton.dev>. GPL v2 — see
[`COPYING`](../COPYING).
