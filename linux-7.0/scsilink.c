// SPDX-License-Identifier: GPL-2.0
/*
 * scsilink.c - DaynaPORT SCSI/Link Ethernet driver for Linux 7.x
 *
 * Copyright (C) 2026 Jeff Flitton <jeff@flitton.dev>
 *
 * A SCSI upper-level device driver that binds to a DaynaPORT SCSI/Link Ethernet
 * adapter (as emulated by BlueSCSI V2 / ZuluSCSI / PiSCSI) and presents it to
 * Linux as a standard Ethernet interface.
 *
 * The device is a SCSI Processor device (type 0x03, vendor "Dayna", product
 * "SCSI/Link") that moves Ethernet frames with vendor SCSI opcodes:
 *   0x08 READ(6)   - receive packet(s)
 *   0x0A WRITE(6)  - transmit a packet
 *   0x09           - retrieve MAC address + stats (18 bytes)
 *   0x0E           - enable/disable the interface
 *
 * The protocol opcodes/framing and the RX record parser live in the shared
 * lib/daynaport.h; this file supplies only the 7.x-specific glue.  Protocol
 * reference: reference/daynaport.md.
 *
 * Architecture:
 *   - Binds as a struct scsi_driver; the SCSI bus probes every connected device
 *     against us and probe() claims the TYPE_PROCESSOR Dayna/SCSI/Link match.
 *   - All SCSI I/O is one synchronous scsi_execute_cmd() call.
 *   - There is no RX interrupt, so RX is polled.  A single per-interface kthread
 *     serializes the device's one-command-at-a-time nature: it sends up to
 *     tx_burst queued frames then issues one READ(6), with no locks beyond the
 *     sk_buff_head's own.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/delay.h>		/* msleep */
#include <linux/jiffies.h>		/* msecs_to_jiffies */
#include <linux/kthread.h>
#include <linux/wait.h>
#include <linux/sched.h>

#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/skbuff.h>
#include <linux/if_ether.h>

#include <scsi/scsi.h>
#include <scsi/scsi_cmnd.h>
#include <scsi/scsi_device.h>
#include <scsi/scsi_driver.h>

#include "daynaport.h"			/* shared DaynaPORT protocol defs + RX parser */

#ifndef SCSILINK_MODULE_NAME
#define SCSILINK_MODULE_NAME "scsilink"
#endif

#ifndef SCSILINK_MODULE_DESCRIPTION
#define SCSILINK_MODULE_DESCRIPTION "DaynaPORT SCSI/Link Ethernet driver"
#endif

/* The diagnostic build variant (linux-7.0/scsilink_diag.c) defines
 * SCSILINK_DIAG=1 before #including this file, turning the Dayna trace (debug
 * bit 2) and the per-command CDB/result trace (bit 4) on unconditionally.  It
 * is always the same source as the normal module, so the two cannot drift. */
#ifndef SCSILINK_DIAG
#define SCSILINK_DIAG 0
#endif

/* Trace gating: a log point fires when its runtime `debug` bit is set OR the
 * compile-time diagnostic variant is built.  Bit 1 (per-READ RX stats) stays
 * runtime-only -- it is a poll-cadence perf knob, not a fault-path trace. */
#define SCSILINK_TRACE(bits)	((debug & (bits)) || SCSILINK_DIAG)

/* ----------------------------------------------------------------------- *
 *  Tunables / constants
 *
 *  DaynaPORT SCSI opcodes, command flags, and RX framing constants live in the
 *  shared, version-independent "daynaport.h" (included above; see
 *  reference/daynaport.md).  The driver-policy tunables below stay here.
 * ----------------------------------------------------------------------- */

/* Default and floor for rx_req_len (below): the allocation length we put in the
 * READ CDB.  It is only a hint -- the device may return less or cap it.  BlueSCSI
 * and ZuluSCSI are both based on SCSI2SD: in blind mode (cdb[5]=0xC0) the
 * firmware packs frames into one response until
 * "total + DAYNAPORT_SCSI_PACKET_MAX + 6 > size" (network.c,
 * DAYNAPORT_SCSI_PACKET_MAX = 1524), bounded by the READ(6) transfer length.
 * 
 * There are two READ paths with different batch optima:
 *  - USB-bridge mode: transfers are capped at the tinyusb MSC endpoint buffer
 *    (512 bytes on the bridge) and the firmware serves one record per READ.  A
 *    large allocation is pure waste (and would over-allocate a 16K DMA buffer
 *    per poll that the bridge can never fill), so keep the default request small
 *    at SCSILINK_RX_REQ (4096) here.
 *  - Native SCSI (real DaynaPORT / SCSI2SD-family behind an HBA): the firmware
 *    packs as many frames as fit the requested length (up to ~1524 bytes each);
 *    the old hard 2-frame guard and the 75/300us Mac-timing sleeps are now
 *    skipped in blind mode (see BlueSCSI network.c), so a 16384-byte request
 *    packs ~10 max-size frames per READ and cuts SCSI round-trips ~5x.  The
 *    native path uses the separate rx_req_len_native / SCSILINK_RX_REQ_NATIVE.
 *
 * The floor matters for both: below ~1530 the firmware cannot pack even one
 * max-size frame, so RX would silently stall -- hence SCSILINK_RX_REQ_MIN.  The
 * ceiling is SCSILINK_RBUF_LEN (requesting more than the buffer is incoherent). */
#define SCSILINK_RX_REQ		4096	/* default rx_req_len, bytes (USB bridge) */
#define SCSILINK_RX_REQ_NATIVE	16384	/* default rx_req_len_native, bytes (native SCSI) */
#define SCSILINK_RX_REQ_MIN	2048	/* floor: >= one full frame + pack overhead */

/* RX SCSI transfer buffer.  Sized generously to hold a large multi-frame
 * response.  We never assume how much the device returns: a batch is a
 * variable-length run of frames (up to what the READ(6) length we request can
 * hold -- ~10 max-size frames at rx_req_len_native=16384) and we do not
 * trust the device's length/flag fields to bound it.  The poll zeroes this
 * WHOLE buffer before each READ so a zero-length terminator always lands after
 * the data (however much arrives), and daynaport_rx_parse() walks records
 * bounded by this length.  No GFP_DMA needed: the block layer bounces for any
 * addressing constraint of the underlying HBA. */
#define SCSILINK_RBUF_LEN	16384
#define SCSILINK_TBUF_LEN	1536	/* one frame + slack */

/* SCSI command timeout / retries.  Keep the timeout generous so a momentarily
 * busy bus does not trigger the mid-layer's reset escalation (which would
 * disturb other targets and clear our enable state). */
#define SCSILINK_TIMEOUT	(10 * HZ)
#define SCSILINK_RETRIES	1
#define SCSILINK_TX_WATCHDOG	(5 * HZ)

/* TX queue depth before we push back on the stack with netif_stop_queue(). */
#define SCSILINK_TXQ_MAX	16

/* Default TX burst: frames to WRITE before yielding the single command slot to
 * one RX poll (see the tx_burst param below for the full rationale). */
#define SCSILINK_TX_BURST	16

/* RX poll cadence.  Policy: while data is flowing, poll at the fast rate; once
 * the device goes empty, hold the fast rate for fast_hold more polls (a
 * download's queue goes briefly empty as TCP's window breathes -- without the
 * hold the next packet would wait up to a full idle interval), then relax to the
 * idle rate.  Tunable at load AND at runtime -- the params are writable and the
 * poll loop reads them live, so the cadence can be swept on a running interface:
 *
 *   modprobe scsilink poll_ms=80 poll0_ms=20 fast_hold=16   # at load
 *   echo 5 > /sys/module/scsilink/parameters/poll0_ms       # live, no reload
 *
 * poll_ms   idle rate: interval between READs when no data is waiting.
 * poll0_ms  fast rate: interval while data is flowing (and during the hold).
 * fast_hold number of empty polls to stay fast before relaxing to idle.
 */
static int poll_ms   = 80;
static int poll0_ms  = 20;
static int fast_hold = 16;
module_param(poll_ms,   int, 0644);
module_param(poll0_ms,  int, 0644);
module_param(fast_hold, int, 0644);
MODULE_PARM_DESC(poll_ms,   "RX idle poll interval, milliseconds (default 80)");
MODULE_PARM_DESC(poll0_ms,  "RX fast poll interval, milliseconds (default 20)");
MODULE_PARM_DESC(fast_hold, "empty polls to stay fast before relaxing (default 16)");

/* READ-request length (bytes) placed in the CDB; the device may cap or ignore
 * it.  Writable at load and at runtime; the set handler validates and clamps
 * every write to [SCSILINK_RX_REQ_MIN, SCSILINK_RBUF_LEN], so the poll path can
 * use it unguarded. */
static int rx_req_len = SCSILINK_RX_REQ;

static int scsilink_set_rx_req_len(const char *val, const struct kernel_param *kp)
{
	int n, c, ret;

	ret = kstrtoint(val, 0, &n);
	if (ret)
		return ret;

	c = clamp(n, SCSILINK_RX_REQ_MIN, SCSILINK_RBUF_LEN);
	if (c != n)
		pr_warn("scsilink: rx_req_len %d out of [%d, %d]; using %d\n",
			n, SCSILINK_RX_REQ_MIN, SCSILINK_RBUF_LEN, c);
	rx_req_len = c;
	return 0;
}

static const struct kernel_param_ops scsilink_rx_req_len_ops = {
	.set = scsilink_set_rx_req_len,
	.get = param_get_int,
};
module_param_cb(rx_req_len, &scsilink_rx_req_len_ops, &rx_req_len, 0644);
MODULE_PARM_DESC(rx_req_len,
	"READ request length in bytes (USB-bridge path; tinyusb endpoint caps "
	"transfers at 512B, so a large value here is waste); device may cap or "
	"ignore it (default 4096, clamped to [2048, 16384])");

/* Native-SCSI READ-request length.  This is the allocation length placed in the
 * READ(6) CDB for the NON-bridge path, where BlueSCSI packs as many frames as
 * fit the request (see SCSILINK_RX_REQ_NATIVE).  Kept separate from rx_req_len
 * so the USB-bridge default stays small (tinyusb 512-byte endpoint) while native
 * SCSI batches ~10 frames per READ.  Runtime-writable; clamped to
 * [SCSILINK_RX_REQ_MIN, SCSILINK_RBUF_LEN]. */
static int rx_req_len_native = SCSILINK_RX_REQ_NATIVE;

static int scsilink_set_rx_req_len_native(const char *val,
					  const struct kernel_param *kp)
{
	int n, c, ret;

	ret = kstrtoint(val, 0, &n);
	if (ret)
		return ret;

	c = clamp(n, SCSILINK_RX_REQ_MIN, SCSILINK_RBUF_LEN);
	if (c != n)
		pr_warn("scsilink: rx_req_len_native %d out of [%d, %d]; using %d\n",
			n, SCSILINK_RX_REQ_MIN, SCSILINK_RBUF_LEN, c);
	rx_req_len_native = c;
	return 0;
}

static const struct kernel_param_ops scsilink_rx_req_len_native_ops = {
	.set = scsilink_set_rx_req_len_native,
	.get = param_get_int,
};
module_param_cb(rx_req_len_native, &scsilink_rx_req_len_native_ops,
		&rx_req_len_native, 0644);
MODULE_PARM_DESC(rx_req_len_native,
	"READ request length in bytes (native-SCSI path; BlueSCSI packs ~10 "
	"frames per READ at 16384); device may cap or ignore it "
	"(default 16384, clamped to [2048, 16384])");

/* TX fairness knob: the maximum number of frames to WRITE before the poll loop
 * yields the device's single command slot to one RX poll.  Larger favors upload
 * throughput (back-to-back WRITEs amortize per-command SCSI overhead); smaller
 * favors RX fairness (inbound ACKs/replies drain sooner, so the adapter's RX
 * FIFO overflows less under a sustained upload).  Writable at load and at
 * runtime; the set handler clamps every write to [1, SCSILINK_TXQ_MAX] so the
 * poll loop can read it unguarded -- 0 would stall TX outright, and a burst
 * larger than the queue can hold just drains it whole. */
static int tx_burst = SCSILINK_TX_BURST;

static int scsilink_set_tx_burst(const char *val, const struct kernel_param *kp)
{
	int n, c, ret;

	ret = kstrtoint(val, 0, &n);
	if (ret)
		return ret;

	c = clamp(n, 1, SCSILINK_TXQ_MAX);
	if (c != n)
		pr_warn("scsilink: tx_burst %d out of [1, %d]; using %d\n",
			n, SCSILINK_TXQ_MAX, c);
	tx_burst = c;
	return 0;
}

static const struct kernel_param_ops scsilink_tx_burst_ops = {
	.set = scsilink_set_tx_burst,
	.get = param_get_int,
};
module_param_cb(tx_burst, &scsilink_tx_burst_ops, &tx_burst, 0644);
MODULE_PARM_DESC(tx_burst,
	"max frames to send before yielding to one RX poll "
	"(default 16, clamped to [1, 16])");

/* Global debug knob, off by default; writable at runtime like the cadence
 * knobs.  It is a bitmask:
 *   1 - per-READ RX stats (yield + rate every 256 READs -- the RX bottleneck
 *       varies by HBA/CPU and these targets have no profiler, so that line is
 *       the field diagnostic for poll cadence),
 *   2 - Dayna trace: probe CDB/result lines plus one-shot fault breadcrumbs
 *       (first transport error, first RX poll / RX parse error / xmit / TX
 *       timeout after a failed enable, first multi-chunk reassembled frame),
 *   4 - full per-command CDB/result trace for the DaynaPORT opcodes (every
 *       READ/WRITE/enable/stats command pair -- noisy, for deep protocol
 *       capture).
 * The one-shot latches reset on each probe.  The diagnostic build variant
 * (scsilink_diag.ko, SCSILINK_DIAG=1) forces bits 2 and 4 on. */
static int debug = 0;
module_param(debug, int, 0644);
MODULE_PARM_DESC(debug,
	"bitmask: 1=RX read stats, 2=Dayna trace (probe + one-shot fault "
	"breadcrumbs), 4=per-command CDB/result trace (default 0=off)");

/* ----------------------------------------------------------------------- *
 *  Per-interface state.  Lives in netdev_priv(dev) (allocated by alloc_etherdev).
 * ----------------------------------------------------------------------- */

struct scsilink {
	struct scsi_device	*sdev;		/* our SCSI target */
	struct net_device	*dev;		/* the net interface */
	struct task_struct	*poll_task;	/* RX/TX serializing kthread */
	wait_queue_head_t	wq;		/* wakes the kthread on TX/stop */
	struct sk_buff_head	txq;		/* frames queued by ndo_start_xmit */
	u8			*rbuf;		/* RX transfer buffer */
	u8			*tbuf;		/* TX transfer buffer */
	u8			*rreasm;	/* RX chunk reassembly buffer (USB bridge) */
	int			rreasm_len;	/* bytes accumulated in rreasm */
	bool			usb_bridge;	/* behind a USB-SCSI bridge: chunk RX/TX */
	int			fast_left;	/* fast polls remaining after activity */
	bool			diag_enable_failed;
	bool			diag_first_error_logged;
	bool			diag_first_xmit_logged;
	bool			diag_first_rx_poll_logged;
	bool			diag_first_rx_parse_error_logged;
	bool			diag_first_tx_timeout_logged;
	bool			diag_first_chunked_logged;
	u32			diag_enable_result;
};

/* ----------------------------------------------------------------------- *
 *  SCSI helper
 * ----------------------------------------------------------------------- */

/*
 * Issue one 6-byte-CDB SCSI command synchronously and block until it completes.
 * Process (kthread / probe) context only.  Returns the scsi_execute_cmd result
 * (0 == good); callers that care check for nonzero, the RX path ignores it (see
 * scsilink_rx_poll).
 */
static int scsilink_scsi(struct scsilink *dp, const unsigned char *cdb,
			 blk_opf_t opf, void *buf, unsigned int len)
{
	struct device *gendev = &dp->sdev->sdev_gendev;
	int err;

	if (SCSILINK_TRACE(4)) {
		unsigned char op = cdb[0];

		if (op == SCSILINK_CMD_ENABLE || op == SCSILINK_CMD_STATS ||
		    op == SCSILINK_CMD_RECV || op == SCSILINK_CMD_SEND) {
			dev_warn(gendev,
				 "scsilink: cmd opcode=0x%02x cdb=%02x %02x %02x %02x %02x %02x len=%u opf=0x%x\n",
				 op, cdb[0], cdb[1], cdb[2], cdb[3], cdb[4], cdb[5], len, opf);
		}
	}

	err = scsi_execute_cmd(dp->sdev, cdb, opf, buf, len,
			       SCSILINK_TIMEOUT, SCSILINK_RETRIES, NULL);

	if (SCSILINK_TRACE(2)) {
		if (dp->diag_enable_failed && !dp->diag_first_error_logged && err) {
			dev_warn(gendev,
				 "scsilink: first transport error after enable failure opcode=0x%02x raw=0x%x host=0x%x status=0x%x len=%u\n",
				 cdb[0], err, host_byte(err), status_byte(err), len);
			dp->diag_first_error_logged = true;
		}
	}
	if (SCSILINK_TRACE(4)) {
		unsigned char op = cdb[0];

		if (op == SCSILINK_CMD_ENABLE || op == SCSILINK_CMD_STATS ||
		    op == SCSILINK_CMD_RECV || op == SCSILINK_CMD_SEND) {
			dev_warn(gendev,
				 "scsilink: result opcode=0x%02x raw=0x%x host=0x%x status=0x%x len=%u\n",
				 op, err, host_byte(err), status_byte(err), len);
		}
	}
	return err;
}

static void scsilink_log_result(struct device *gendev, const char *tag, int err)
{
	if (!err)
		return;

	dev_warn(gendev,
		 "scsilink: %s raw=0x%x host=0x%x status=0x%x\n",
		 tag, err, host_byte(err), status_byte(err));
}

/* ----------------------------------------------------------------------- *
 *  Receive
 * ----------------------------------------------------------------------- */

/*
 * Deliver one frame (FCS already stripped) up to the stack.  This is the
 * version-specific half of the RX path: the record-walking lives in the shared
 * daynaport_rx_parse() (daynaport.h), which invokes this callback once per good
 * frame.  ctx is our per-interface state.
 */
static void scsilink_deliver(void *ctx, const unsigned char *frame, int len)
{
	struct scsilink *dp = ctx;
	struct net_device *dev = dp->dev;
	struct sk_buff *skb;

	skb = netdev_alloc_skb_ip_align(dev, len);
	if (!skb) {
		dev->stats.rx_dropped++;
		return;
	}
	skb_put_data(skb, frame, len);
	skb->protocol = eth_type_trans(skb, dev);
	dev->stats.rx_bytes += len;
	dev->stats.rx_packets++;
	netif_rx(skb);
}

/* Chunk-path diagnostics: a frame that arrived split across multiple READ(6)s
 * (only possible behind a USB MSC bridge, where each transfer is capped at the
 * endpoint buffer).  With the Dayna trace active (debug bit 2, or the diag
 * build), log the first such frame once so a capture can confirm large-frame
 * reassembly actually happens; with the per-command trace (bit 4), log every
 * reassembled frame with its chunk count and wire size (including FCS). */
static void scsilink_trace_chunked(struct scsilink *dp, int chunks, int reasm)
{
	if (SCSILINK_TRACE(2)) {
		if (!dp->diag_first_chunked_logged) {
			dev_warn(&dp->dev->dev,
				 "scsilink: first multi-chunk frame: %d READ(6) chunks, %d bytes (incl FCS)\n",
				 chunks, reasm);
			dp->diag_first_chunked_logged = true;
		}
	}
	if (SCSILINK_TRACE(4)) {
		dev_warn(&dp->dev->dev,
			 "scsilink: frame reassembled from %d READ(6) chunks, %d bytes (incl FCS)\n",
			 chunks, reasm);
	}
}

/*
 * Issue one READ(6) and deliver whatever frames come back.  The DaynaPORT ends
 * the DATA-IN phase early (variable-length responses), which the HBA reports as
 * a short transfer -- so we trust the self-describing, length-checked buffer
 * rather than the SCSI result and parse regardless.  Returns the TOTAL frame
 * count delivered (nonzero keeps the poll loop hot, polling the next READ
 * back-to-back); the unicast (to-us) count comes back via *ucast and drives the
 * fast/idle backoff, so broadcast/multicast chatter is delivered but does not
 * pin us in fast-poll.
 */
static int scsilink_rx_poll(struct scsilink *dp, int *ucast)
{
	unsigned char cdb[6];
	struct daynaport_rx_diag rxdiag = { 0 };
	int errors = 0;
	int got = 0;

	*ucast = 0;

	/* Pre-zero the whole buffer so the bytes just past the device's data read
	 * back as a zero-length header -- which is how the parsers know to stop.
	 * Zero the ENTIRE buffer, not just the requested length: the buffer is sized
	 * for a worst-case response and we rely on the cleared terminator landing
	 * after whatever arrives, so a short pre-zero could leave stale bytes that
	 * parse as a bogus record. */
	memset(dp->rbuf, 0, SCSILINK_RBUF_LEN);

	if (dp->usb_bridge) {
		/* USB MSC bridge with multi-frame batching: the firmware packs
		 * multiple frame records into a single READ(6) response when they
		 * fit, so we use the same multi-frame parser as the native SCSI
		 * path.  The buffer is pre-zeroed above so the parser's
		 * zero-length terminator detection works.  For frames that still
		 * exceed the endpoint buffer (should not happen with standard
		 * Ethernet MTU), the firmware streams them across multiple READs
		 * using the chunk flag — but with multi-frame batching the common
		 * case is 2+ frames per READ, cutting SCSI round-trips ~50%. */
		daynaport_cdb6_recv(cdb, rx_req_len, SCSILINK_RECV_FLAG);
		scsilink_scsi(dp, cdb, REQ_OP_DRV_IN, dp->rbuf,
			      SCSILINK_RBUF_LEN);

		got = daynaport_rx_parse(dp->rbuf, SCSILINK_RBUF_LEN,
					 scsilink_deliver, dp, &errors, ucast,
					 &rxdiag);
	} else {
		daynaport_cdb6_recv(cdb, rx_req_len_native, SCSILINK_RECV_FLAG);
		scsilink_scsi(dp, cdb, REQ_OP_DRV_IN, dp->rbuf,
			      SCSILINK_RBUF_LEN);

		got = daynaport_rx_parse(dp->rbuf, SCSILINK_RBUF_LEN,
					 scsilink_deliver, dp, &errors, ucast,
					 &rxdiag);
	}
	dp->dev->stats.rx_errors += errors;

	if (SCSILINK_TRACE(2)) {
		if (dp->diag_enable_failed && !dp->diag_first_rx_poll_logged) {
			dev_warn(&dp->dev->dev,
				 "scsilink: first RX poll after enable failure got=%d ucast=%d errors=%d depth=%u\n",
				 got, *ucast, errors, skb_queue_len(&dp->txq));
			dp->diag_first_rx_poll_logged = true;
		}
		if (dp->diag_enable_failed && errors && !dp->diag_first_rx_parse_error_logged) {
			dev_warn(&dp->dev->dev,
				 "scsilink: first RX parse error after enable failure off=%d len=%d avail=%d hdr=%02x %02x %02x %02x %02x %02x\n",
				 rxdiag.bad_off, rxdiag.bad_len, rxdiag.bad_avail,
				 rxdiag.bad_hdr[0], rxdiag.bad_hdr[1], rxdiag.bad_hdr[2],
				 rxdiag.bad_hdr[3], rxdiag.bad_hdr[4], rxdiag.bad_hdr[5]);
			dp->diag_first_rx_parse_error_logged = true;
		}
	}

	/* Optional RX diagnostics (debug & 1, off by default): per-READ yield +
	 * rate every 256 READs -- tells arrival-limited (mostly empty reads) from
	 * host-pull-limited (full batches at a low read rate) on a given HBA/CPU.
	 * Counters aggregate across all interfaces; fine for one DaynaPORT. */
	if (debug & 1) {
		static unsigned long dbg_reads, dbg_empty, dbg_frames, dbg_t0;

		if (dbg_reads == 0)
			dbg_t0 = jiffies;
		dbg_reads++;
		dbg_frames += got;
		if (got == 0)
			dbg_empty++;
		if (dbg_reads >= 256) {
			unsigned long dt = jiffies - dbg_t0;

			if (dt == 0)
				dt = 1;
			netdev_info(dp->dev,
				    "dbg 256 reads/%lu ticks = %lu reads/s, %lu empty, "
				    "%lu frames (%lu.%02lu per read)\n",
				    dt, (256UL * HZ) / dt, dbg_empty, dbg_frames,
				    dbg_frames / 256, ((dbg_frames % 256) * 100) / 256);
			dbg_reads = dbg_empty = dbg_frames = 0;
		}
	}

	return got;
}

/* ----------------------------------------------------------------------- *
 *  Transmit
 * ----------------------------------------------------------------------- */

/* Transmit one frame via WRITE(6).  kthread context. */
static void scsilink_tx_one(struct scsilink *dp, struct sk_buff *skb)
{
	struct net_device *dev = dp->dev;
	unsigned char cdb[6];
	int len = skb->len;
	int orig;
	int off = 0;

	if (len > SCSILINK_MAXFRAME)
		len = SCSILINK_MAXFRAME;
	if (skb_copy_bits(skb, 0, dp->tbuf, len)) {
		dev->stats.tx_errors++;
		return;
	}
	if ((SCSILINK_TRACE(2)) && dp->diag_enable_failed && !dp->diag_first_xmit_logged) {
		dev_warn(&dev->dev,
			 "scsilink: first xmit after enable failure len=%d txq=%u fast_left=%d stopped=%d\n",
			 len, skb_queue_len(&dp->txq), dp->fast_left,
			 netif_queue_stopped(dev));
		dp->diag_first_xmit_logged = true;
	}
	if (len < SCSILINK_MINFRAME) {		/* pad runt frames */
		memset(dp->tbuf + len, 0, SCSILINK_MINFRAME - len);
		len = SCSILINK_MINFRAME;
	}
	orig = len;

	if (!dp->usb_bridge) {
		daynaport_cdb6(cdb, SCSILINK_CMD_SEND, len, SCSILINK_SEND_FLAG);

		if (scsilink_scsi(dp, cdb, REQ_OP_DRV_OUT, dp->tbuf, len)) {
			dev->stats.tx_errors++;
			return;
		}
	} else {
		/* USB MSC bridge: each WRITE(6) is capped at the bridge's endpoint
		 * buffer (512 bytes), so split the (padded) frame into chunks.  Every
		 * chunk except the last carries SCSILINK_TX_CHUNK_FLAG in cdb[5]; the
		 * bridge reassembles and transmits when the flag-clear chunk arrives.
		 * On a mid-chain failure, send a zero-length WRITE(6) to make the
		 * bridge drop its partial reassembly (see bridge_network_write). */
		while (len > 0) {
			int chunk = len;
			unsigned char flag;

			if (chunk > SCSILINK_TX_CHUNK)
				chunk = SCSILINK_TX_CHUNK;
			flag = (chunk < len) ? SCSILINK_TX_CHUNK_FLAG
					     : SCSILINK_SEND_FLAG;

			daynaport_cdb6(cdb, SCSILINK_CMD_SEND, chunk, flag);
			if (scsilink_scsi(dp, cdb, REQ_OP_DRV_OUT,
					  dp->tbuf + off, chunk)) {
				dev->stats.tx_errors++;
				if (flag == SCSILINK_TX_CHUNK_FLAG) {
					daynaport_cdb6(cdb, SCSILINK_CMD_SEND,
						       0, SCSILINK_SEND_FLAG);
					scsilink_scsi(dp, cdb, REQ_OP_DRV_IN,
						      NULL, 0); /* abort */
				}
				return;
			}
			off += chunk;
			len -= chunk;
		}
	}
	dev->stats.tx_packets++;
	dev->stats.tx_bytes += orig;
}

/* ----------------------------------------------------------------------- *
 *  Poll kthread - the single thread that serializes all device I/O
 * ----------------------------------------------------------------------- */

static int scsilink_poll_thread(void *arg)
{
	struct scsilink *dp = arg;
	struct sk_buff *skb;
	bool fast = false;
	bool rx_hot = false;
	int n, ucast;

	while (!kthread_should_stop()) {
		int sent = 0;

		/* Wait until a frame is queued, we're asked to stop, or the poll
		 * interval elapses -- UNLESS the last READ returned data, in which case
		 * poll the next one back-to-back.  A saturated download always has more
		 * queued, and the synchronous READ itself paces us, so we drain at bus
		 * speed instead of one batch per poll interval; we sleep only once a
		 * READ comes back empty.  The cadence knobs are read live here, so
		 * runtime sysfs writes take effect on the next sleep without a reload.
		 *
		 * Behind a USB bridge the device serves one record per READ and the
		 * inter-frame gaps are small, so the fast-poll sleep (20 ms at default
		 * poll0_ms) between frames is the throughput ceiling.  While the
		 * fast/idle backoff holds us fast (fast_left > 0, so at most fast_hold
		 * polls after the last unicast), skip the sleep entirely: the
		 * synchronous READ blocks until the device has a record ready, and the
		 * hold counter relaxes us back to the idle interval once the link goes
		 * quiet.  This fast-skip applies to BOTH the USB bridge and native SCSI:
		 * a bursty inbound stream (e.g. a ping flood) alternates full/empty
		 * reads, and sleeping on every empty read (even at poll0_ms) makes us
		 * miss the next burst and drop to a few tens of reads/sec -- riding the
		 * fast backoff straight through the gaps keeps us polling back-to-back
		 * so a saturated input is drained at bus speed. */
		if (!rx_hot && !fast) {
			int ms = fast ? poll0_ms : poll_ms;
			unsigned long to = max_t(unsigned long, msecs_to_jiffies(ms), 1);

			wait_event_interruptible_timeout(dp->wq,
					!skb_queue_empty(&dp->txq) || kthread_should_stop(),
					to);
		}
		if (kthread_should_stop())
			break;

		/* Send at most tx_burst frames before yielding the device's single
		 * command slot to the RX poll below.  The device does one command at
		 * a time: while we hold the bus writing, inbound frames (ACKs, ping
		 * replies) pile up in the adapter's small RX FIFO and can overflow.
		 * Capping the burst makes the loop a weighted tx_burst:1 round-robin
		 * that guarantees RX a turn every tx_burst frames. */
		while (sent < tx_burst && (skb = skb_dequeue(&dp->txq)) != NULL) {
			scsilink_tx_one(dp, skb);
			dev_consume_skb_any(skb);
			sent++;
		}
		if (netif_queue_stopped(dp->dev))
			netif_wake_queue(dp->dev);

		/* One RX poll.  Any frames returned mark RX "hot" so the next READ goes
		 * back-to-back (above); the to-us count drives the shared fast/idle
		 * backoff once a poll comes back empty: fast through a brief hold after
		 * activity (a download's queue goes briefly empty as TCP's window
		 * breathes), idle once that hold is spent.  Broadcast/multicast is
		 * delivered but does not sustain fast-poll. */
		n = scsilink_rx_poll(dp, &ucast);
		rx_hot = (n > 0);
		fast = daynaport_poll_fast(ucast, &dp->fast_left, fast_hold);
	}
	return 0;
}

/* ----------------------------------------------------------------------- *
 *  net_device_ops
 * ----------------------------------------------------------------------- */

static int scsilink_open(struct net_device *dev)
{
	struct scsilink *dp = netdev_priv(dev);

	dp->fast_left = 0;
	dp->rreasm_len = 0;		/* the firmware resets its chunk state on ENABLE */
	dp->poll_task = kthread_run(scsilink_poll_thread, dp, "scsilink/%s",
				    dev->name);
	if (IS_ERR(dp->poll_task)) {
		int err = PTR_ERR(dp->poll_task);

		dp->poll_task = NULL;
		return err;
	}
	netif_start_queue(dev);
	return 0;
}

static int scsilink_stop(struct net_device *dev)
{
	struct scsilink *dp = netdev_priv(dev);

	netif_stop_queue(dev);
	if (dp->poll_task) {
		/* Blocks until any in-flight scsi_execute_cmd() returns (<= the
		 * 10s command timeout); the kthread won't start another. */
		kthread_stop(dp->poll_task);
		dp->poll_task = NULL;
	}
	skb_queue_purge(&dp->txq);
	return 0;
}

static netdev_tx_t scsilink_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct scsilink *dp = netdev_priv(dev);

	/* Cannot sleep here; hand the frame to the kthread.  sk_buff_head has its
	 * own lock, so no extra locking and no racy tx_pending flag. */
	skb_queue_tail(&dp->txq, skb);
	if (skb_queue_len(&dp->txq) >= SCSILINK_TXQ_MAX)
		netif_stop_queue(dev);
	wake_up_interruptible(&dp->wq);
	return NETDEV_TX_OK;
}

static void scsilink_tx_timeout(struct net_device *dev, unsigned int txqueue)
{
	struct scsilink *dp = netdev_priv(dev);

	if ((SCSILINK_TRACE(2)) && dp->diag_enable_failed && !dp->diag_first_tx_timeout_logged) {
		dev_warn(&dev->dev,
			 "scsilink: first TX timeout after enable failure queue=%u txqueue=%u fast_left=%d stopped=%d\n",
			 skb_queue_len(&dp->txq), txqueue, dp->fast_left,
			 netif_queue_stopped(dev));
		dp->diag_first_tx_timeout_logged = true;
	}
	netdev_warn(dev, "TX timeout\n");
	dev->stats.tx_errors++;
	netif_wake_queue(dev);
}

static const struct net_device_ops scsilink_netdev_ops = {
	.ndo_open		= scsilink_open,
	.ndo_stop		= scsilink_stop,
	.ndo_start_xmit		= scsilink_xmit,
	.ndo_tx_timeout		= scsilink_tx_timeout,
	.ndo_set_mac_address	= eth_mac_addr,
	.ndo_validate_addr	= eth_validate_addr,
};

/* ----------------------------------------------------------------------- *
 *  SCSI driver: probe / remove
 * ----------------------------------------------------------------------- */

/* Does this SCSI device look like a DaynaPORT SCSI/Link? */
static bool is_scsilink(struct scsi_device *sdev)
{
	return sdev->type == TYPE_PROCESSOR &&
	       !memcmp(sdev->vendor, SCSILINK_VENDOR, sizeof(SCSILINK_VENDOR) - 1) &&
	       !memcmp(sdev->model,  SCSILINK_MODEL,  sizeof(SCSILINK_MODEL)  - 1);
}

/* Is this DaynaPORT reached through a USB SCSI bridge (usb-storage)?  Such
 * bridges cap every SCSI transfer at their MSC endpoint buffer (512 bytes on
 * BlueSCSI), so the firmware splits frames larger than that across multiple
 * READ(6)/WRITE(6)s and this driver must reassemble / split accordingly (see
 * the chunking constants in daynaport.h).  Native SCSI -- a real DaynaPORT, or
 * an emulator behind a PCI SCSI HBA -- never chunks and keeps the classic
 * protocol.  usb-storage attaches its SCSI host to a usb_interface, so walking
 * up from the scsi_device's node lands on the "usb" bus; the bus-name check is
 * deliberately header-free (the usb_bus_type symbol is not in every kernel's
 * exported headers). */
static bool scsilink_on_usb(struct scsi_device *sdev)
{
	struct device *d = &sdev->sdev_gendev;

	while (d) {
		if (d->bus && d->bus->name && !strcmp(d->bus->name, "usb"))
			return true;
		d = d->parent;
	}
	return false;
}

static int scsilink_probe(struct scsi_device *sdev)
{
	struct device *gendev = &sdev->sdev_gendev;
	struct net_device *dev;
	struct scsilink *dp;
	unsigned char cdb[6];
	int err;

	if (!is_scsilink(sdev))
		return -ENODEV;

	if (scsi_device_get(sdev))
		return -ENODEV;

	dev = alloc_etherdev(sizeof(struct scsilink));
	if (!dev) {
		err = -ENOMEM;
		goto put_sdev;
	}
	SET_NETDEV_DEV(dev, gendev);

	dp = netdev_priv(dev);
	dp->sdev = sdev;
	dp->dev  = dev;
	dp->usb_bridge = scsilink_on_usb(sdev);
	dp->rreasm_len = 0;
	skb_queue_head_init(&dp->txq);
	init_waitqueue_head(&dp->wq);
	dp->diag_enable_failed = false;
	dp->diag_first_error_logged = false;
	dp->diag_first_xmit_logged = false;
	dp->diag_first_rx_poll_logged = false;
	dp->diag_first_rx_parse_error_logged = false;
	dp->diag_first_tx_timeout_logged = false;
	dp->diag_first_chunked_logged = false;
	dp->diag_enable_result = 0;

	dp->rbuf = kmalloc(SCSILINK_RBUF_LEN, GFP_KERNEL);
	dp->tbuf = kmalloc(SCSILINK_TBUF_LEN, GFP_KERNEL);
	dp->rreasm = kmalloc(SCSILINK_RX_MAXREC, GFP_KERNEL);
	if (!dp->rbuf || !dp->tbuf || !dp->rreasm) {
		err = -ENOMEM;
		goto free_bufs;
	}

	dev->netdev_ops     = &scsilink_netdev_ops;
	dev->watchdog_timeo = SCSILINK_TX_WATCHDOG;

	/* Bring the adapter up: ENABLE (0x0E), wait the required ~0.5s settle,
	 * then read the MAC + stats (0x09).  Enable once here, not per open. */
	daynaport_cdb6(cdb, SCSILINK_CMD_ENABLE, 0, SCSILINK_ENABLE_FLAG);
	if (SCSILINK_TRACE(2))
		dev_warn(gendev,
			 "scsilink: enable cdb=%02x %02x %02x %02x %02x %02x\n",
			 cdb[0], cdb[1], cdb[2], cdb[3], cdb[4], cdb[5]);
	err = scsilink_scsi(dp, cdb, REQ_OP_DRV_IN, NULL, 0);
	if (SCSILINK_TRACE(2)) {
		scsilink_log_result(gendev, "enable result", err);
		dp->diag_enable_result = err;
	}
	if (err) {
		if (SCSILINK_TRACE(2))
			dp->diag_enable_failed = true;
		dev_warn(gendev, "scsilink: enable failed (0x%x)\n", err);
		if (SCSILINK_TRACE(2))
			dev_warn(gendev,
				 "scsilink: keep watching for first transport error and USB reset churn\n");
		msleep(500);
		err = scsilink_scsi(dp, cdb, REQ_OP_DRV_IN, NULL, 0);
		if (SCSILINK_TRACE(2))
			scsilink_log_result(gendev, "enable retry result", err);
		if (err) {
			dev_err(gendev,
				"scsilink: enable retry failed (0x%x); not registering netdev\n",
				err);
			err = -EIO;
			goto free_bufs;
		}
		if (SCSILINK_TRACE(2)) {
			dp->diag_enable_failed = false;
			dev_warn(gendev,
				 "scsilink: enable retry succeeded; clearing failed-enable latch\n");
		}
	}
	msleep(500);

	daynaport_cdb6(cdb, SCSILINK_CMD_STATS, SCSILINK_STATS_LEN, 0);
	if (SCSILINK_TRACE(2))
		dev_warn(gendev,
			 "scsilink: stats cdb=%02x %02x %02x %02x %02x %02x\n",
			 cdb[0], cdb[1], cdb[2], cdb[3], cdb[4], cdb[5]);
	err = scsilink_scsi(dp, cdb, REQ_OP_DRV_IN, dp->rbuf, SCSILINK_STATS_LEN);
	if (SCSILINK_TRACE(2))
		scsilink_log_result(gendev, "stats result", err);
	if (err) {
		dev_err(gendev, "scsilink: MAC read failed (0x%x)\n", err);
		err = -EIO;
		goto free_bufs;
	}
	eth_hw_addr_set(dev, dp->rbuf);		/* first 6 bytes = MAC */
	if (SCSILINK_TRACE(2))
		dev_info(gendev, "scsilink: stats MAC=%pM\n", dp->rbuf);

	err = register_netdev(dev);
	if (err)
		goto free_bufs;

	dev_set_drvdata(gendev, dp);
	netdev_info(dev, "DaynaPORT SCSI/Link, MAC %pM%s\n", dev->dev_addr,
		    dp->usb_bridge ? ", USB bridge (chunked RX/TX)" : "");
	return 0;

free_bufs:
	kfree(dp->rreasm);
	kfree(dp->rbuf);
	kfree(dp->tbuf);
	free_netdev(dev);
put_sdev:
	scsi_device_put(sdev);
	return err;
}

static void scsilink_remove(struct scsi_device *sdev)
{
	struct scsilink *dp = dev_get_drvdata(&sdev->sdev_gendev);
	struct net_device *dev = dp->dev;

	unregister_netdev(dev);		/* runs ndo_stop: kthread_stop + txq purge */
	kfree(dp->rreasm);
	kfree(dp->rbuf);
	kfree(dp->tbuf);
	free_netdev(dev);		/* frees dp (it is netdev_priv) */
	scsi_device_put(sdev);
}

/* ----------------------------------------------------------------------- *
 *  Module glue.  Registers as an upper-level SCSI device driver: the SCSI bus
 *  probes every connected device against us, and because no in-tree ULD claims
 *  TYPE_PROCESSOR, the Dayna/SCSI/Link device is left for us to bind.
 * ----------------------------------------------------------------------- */

static struct scsi_driver scsilink_template = {
	.gendrv = {
		.name	= SCSILINK_MODULE_NAME,
		.owner	= THIS_MODULE,
	},
	.probe	= scsilink_probe,
	.remove	= scsilink_remove,
};

static int __init scsilink_init(void)
{
	return scsi_register_driver(&scsilink_template);
}

static void __exit scsilink_exit(void)
{
	scsi_unregister_driver(&scsilink_template);
}

module_init(scsilink_init);
module_exit(scsilink_exit);

MODULE_DESCRIPTION(SCSILINK_MODULE_DESCRIPTION);
MODULE_AUTHOR("Jeff Flitton <jeff@flitton.dev>");
MODULE_LICENSE("GPL");
#if !defined(SCSILINK_NO_ALIAS) || !SCSILINK_NO_ALIAS
MODULE_ALIAS_SCSI_DEVICE(TYPE_PROCESSOR);
#endif
