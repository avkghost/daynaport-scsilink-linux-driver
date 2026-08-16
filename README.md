# daynaport-scsilink-linux-driver

A loadable Ethernet driver for the **DaynaPORT SCSI/Link** SCSI-to-Ethernet
adapter, as emulated by [ZuluSCSI](https://zuluscsi.com/), [BlueSCSI V2](https://bluescsi.com/), 
and [PiSCSI](https://github.com/PiSCSI/piscsi).

It binds to the SCSI processor device the adapter presents and exposes it as a
standard Ethernet interface (e.g. `eth0`).  Each
driver builds out-of-tree as a loadable module against its kernel's source.

The Linux SCSI and networking subsystems were rewritten many times across the
2.0 → 7.x span, so a single source file can't span them. Instead the repo holds
**one self-contained driver per kernel era**, each in its own directory, sharing
only what is genuinely version-independent (the DaynaPORT protocol logic).

## How it works

The adapter presents on the SCSI bus as a *processor* device. The driver binds to
it and moves Ethernet frames over ordinary SCSI commands — WRITE(6) to send,
READ(6) to receive — exposing a normal `eth0`-style interface to the network
stack. A handful of device traits shape every version of the driver:

- **No receive interrupt.** Nothing on the bus signals an inbound frame, so
  receive has to *poll* with READ(6) commands. Transmit never polls — the stack
  hands the driver a frame only when there is one to send.
- **One command at a time.** The adapter has a single command slot and cannot
  transmit and receive at once, and its RX FIFO is small — so the driver must
  arbitrate the bus between sending and polling. Lean too hard either way and the
  other side stalls (upload throughput vs. draining inbound before the FIFO
  overflows).
- **Productive reads run back-to-back.** A READ that returns frames is followed
  immediately by the next, so a live download runs at the speed of the SCSI
  round-trip; only *empty* polling — probing when nothing is waiting — needs
  pacing. The receive ceiling is set by the per-READ round-trip and the adapter,
  not by how fast the host polls.
- **Two-frame batch cap on SCSI2SD targets.** ZuluSCSI and BlueSCSI are both based
  on SCSI2SD, whose firmware caps a batch at 2 frames; requesting more per READ
  gains nothing on those targets.

How each driver tunes this — poll-cadence knobs, the TX/RX arbitration limit, and
whether parameters are writable at runtime — lives in the per-kernel README, since
it depends on what each era's kernel allows.

## BlueSCSI bridge mode and chunked transfers

BlueSCSI V2's "DaynaPORT" is a **Pico-W-based Wi-Fi bridge**, not a wired NIC:
it presents the SCSI/Link processor device on the SCSI bus and bridges Ethernet
frames at layer 2, so the *Linux host* owns the IP stack and talks to the adapter
over ordinary SCSI commands.  It can be reached two ways:

- **Native SCSI — no chunking.**  Attached over the classic SCSI ribbon (or via
  PiSCSI on a PCI HBA), the device honours multi-frame READ(6)s up to `rx_req_len`
  and takes a whole frame in a single WRITE(6).  Transfers are never chunked.
- **USB MSC bridge — chunked.**  Reached through BlueSCSI's USB Mass-Storage
  device, every SCSI transfer is capped at the bridge's 512-byte endpoint buffer,
  so frames larger than one transfer are split across several commands.  This is
  the "USB bridge" mode, enabled by `usb_bridge=1` on the 2.0/2.4 drivers and
  auto-detected on 7.x (it walks the SCSI device's parent bus chain looking for a
  USB bus).

Chunking uses the `0x20` flag in both directions:

- **RX:** one frame record per READ(6).  A record whose 4-byte flag field has
  bit `0x20` set is a *continuation* of a frame; the flag-clear record is the
  end.  Each record's 2-byte length covers *that chunk only*, so
  `daynaport_rx_chunk()` (in `lib/daynaport.h`) reassembles the full frame —
  which still ends in the usual 4-byte FCS.
- **TX:** a frame goes out as several WRITE(6)s, each at most 506 bytes
  (`SCSILINK_TX_CHUNK`), every chunk except the last carrying flag `0x20` in
  CDB[5]; the bridge reassembles and transmits when the flag-clear final chunk
  arrives.  A zero-length WRITE(6) aborts a partially-sent chain.

The chunked path is what the [`reference/benchmark.md`](reference/benchmark.md)
runbook measures; the protocol details live in
[`reference/daynaport.md`](reference/daynaport.md).

## Supported kernels

| Kernel target | Directory                |
|---------------|--------------------------|
| Linux 2.0.x   | [`linux-2.0/`](linux-2.0/) |
| Linux 2.4.x   | [`linux-2.4/`](linux-2.4/) |
| Linux 7.x     | [`linux-7.0/`](linux-7.0/) |

## Repository layout
```
.
├── README.md          # this file
├── COPYING            # GPLv2 — shared, vendored into each release tarball
├── lib/               # shared, version-independent C
│   └── daynaport.h    # protocol constants + callback-based RX frame parser
├── reference/         # protocol documentation (version-independent)
│   ├── daynaport.md   # DaynaPORT opcode / framing reference
│   ├── benchmark.md   # USB bridge (chunked) mode benchmark runbook
│   └── SLINKCMD.TXT   # Dayna's original SCSI/Link command set
├── make-release.sh    # package one target into a self-contained tarball
├── linux-2.0/         # the Linux 2.0.x driver
│   ├── scsilink.c
│   ├── Makefile
│   ├── install.sh
│   ├── README.md
│   └── CHANGES
├── linux-2.4/         # the Linux 2.4.x driver
│   ├── scsilink.c
│   ├── Makefile
│   ├── install.sh
│   ├── README.md
│   └── CHANGES
└── linux-7.0/         # the Linux 7.x driver
    ├── scsilink.c
    ├── Makefile
    ├── install.sh
    ├── README.md
    └── CHANGES
```

The protocol logic — opcode/framing constants **and** the RX record parser —
lives once in [`lib/daynaport.h`](lib/daynaport.h). It is kernel-API-free and
C89-clean, so the same header compiles under gcc 2.7.x for the 2.0 driver and a
modern toolchain for later ports; each driver supplies its own per-frame delivery
callback that hands packets up the era's network stack.

## Branches

`main` is the only maintained branch. The remote `origin/kernel-2.4` is a
superseded experiment — the 2.4 driver it carried (polling pre-PR #2, no
USB-bridge chunked support) was merged, extended, and continues on `main`
(`linux-2.4/`); the old branch is kept for history only and should not be used.
The remote `origin/multi-kernel` is obsolete.

## License

GPLv2 — see [`COPYING`](COPYING).

## Copyright / Trademarks

Copyright (C) 2026 Jeff Flitton <jeff@flitton.dev> — the original Linux
drivers (`linux-7.0` / `linux-2.4` / `linux-2.0`) and the shared protocol core.
Copyright (C) 2026 Andrei Kazialetski <andrei.kazialetski@gmail.com> — USB-bridge
(chunked) support, the diagnostic build variant, and subsequent improvements.

This project is a reimplementation of a driver for the DaynaPORT SCSI/Link
adapter (Dayna Communications, Inc.).  DaynaPORT and Dayna are trademarks of
Dayna Communications, Inc.  This project is not affiliated with Dayna
Communications, Inc.

All source files are licensed under GPL-2.0 (see `COPYING`); each carries an
`SPDX-License-Identifier: GPL-2.0` marker.
