// SPDX-License-Identifier: GPL-2.0-only
/*
 * zt9612.c - mac80211 driver for the ZTOP ZT9612U (ACEV100) USB Wi-Fi 6 adapter
 *
 * Firmware download: 488-byte bulk blocks, XOR16 checksum over the last
 * block, configuration block, RUN. IPC is request/confirm: every message
 * waits for its CFM (RESET -> VERSION -> channel -> START (~6.5 s) -> config).
 * A 5 s heartbeat 0x05c2 (ASCII payload) keeps the firmware watchdog from
 * resetting the device back to its CD-ROM identity. Every USB transfer is
 * framed as "WLAN" + u16 hlen + u16 type.
 *
 * The protocol comes from USB captures and from reverse engineering of the
 * vendor Windows driver (usbwifi_ndis650.sys, FUN_1400xxxxx names below) and
 * of the device firmware. No vendor code or firmware is included.
 *
 * Forked from the community driver zt9612-linux by Spkicn
 * (https://github.com/Spkicn/zt9612-linux, GPL-2.0).
 */
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/usb.h>
#include <linux/firmware.h>
#include <linux/hex.h>
#include <linux/crc32.h>
#include <linux/mm.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/debugfs.h>
#include <linux/kfifo.h>
#include <linux/kref.h>
#include <linux/wait.h>
#include <linux/completion.h>
#include <linux/workqueue.h>
#include <linux/time.h>
#include <linux/time64.h>
#include <linux/etherdevice.h>
#include <linux/unaligned.h>
#include <net/mac80211.h>
#ifdef ZT9612_DEBUG
#include <linux/miscdevice.h>
#include <linux/idr.h>
#include <linux/poll.h>
#endif

#define DRV_NAME	"zt9612"

#define ZT_VID		0x350B
#define ZT_PID		0x9612
#define EP_OUT_NUM	8
#define EP_IN_NUM	4

#define ZT_BLOCK_SIZE	488
#define SETTINGS_ADDR	0x210CE700
#define MAX_FRAME	1024		/* control / IPC frame limit for the internal RX buffer */
#define MAX_PAYLOAD	(MAX_FRAME - 8)
/*
 * The TX buffer must hold a full-size 802.11 data frame:
 * 2048 - 28 (descriptor) - 8 (WLAN header) = 2012 bytes, enough for a
 * 1500-byte MTU. With 1024 the limit was 988 bytes and larger frames were
 * dropped silently.
 */
#define ZT_TX_BUF_SIZE	2048		/* z->tx / z->txd */
#define ZT_TX_MAX_FRAME	(ZT_TX_BUF_SIZE - TX_DESC_LEN - 8)
/* tx_work: next_txq() rounds per access category and pass */
#define ZT_TXQ_MAX_ROUNDS	128
/*
 * The RX buffer must hold a full-size 802.11 data frame, worst case
 * 2304 (MSDU) + 24 (MAC header) + 8 (LLC/SNAP) + 8 (CCMP) + 8 (WLAN header).
 */
/* fw uploads frames up to frmlen 0x2000 (rxl upload 0x610d7a82) + 8 hdr + 52 desc + 4 pad */
#define ZT_RX_BUF_SIZE	(0x2000 + 0x100)
#define ZT_RX_MAX_FRAME	2048		/* hard per-frame limit; longer is treated as garbage */
/*
 * Interface MTU: standard. A lower limit buys nothing and breaks IPv6, which
 * needs at least 1280 (also the mac80211 minimum).
 */
#define ZT_MAX_MTU	1500
#define RX_FIFO_SIZE	(64 * 1024)
#define HB_INTERVAL_MS	5000
/*
 * Bulk-IN reads kept in flight. The vendor posts one read per RX buffer, up to
 * mac_cfg->rx_buf_cnt = 0x180 (both mac_cfg tables, asserted <= RX_URB_POOL_CNT
 * in FUN_1400750d0). The firmware stops receiving -- ACKs included -- while
 * fewer than 4 reads are free (macif_rx_room 0x610e5ad2, stat 0x610fc340+0x70).
 */
#define ZT_RX_URBS	0x180
static int rx_urbs = ZT_RX_URBS;
module_param(rx_urbs, int, 0444);
MODULE_PARM_DESC(rx_urbs, "bulk-IN reads kept in flight, 8..384 (default 384 as the vendor; each holds a 16 KB buffer)");

static bool fw_fix = true;
module_param(fw_fix, bool, 0444);
MODULE_PARM_DESC(fw_fix, "correct the firmware's calibration fault in the image while loading it (default 1; only the known firmware version is changed)");

static int cal_retry = 2;
module_param(cal_retry, int, 0444);
MODULE_PARM_DESC(cal_retry, "repeat the radio calibration up to this many times when it failed at start-up, 0..5 (default 2; about 7 s each)");
static int rx_retry = 3;
module_param(rx_retry, int, 0444);
MODULE_PARM_DESC(rx_retry, "times to restart an adapter whose receiver often comes up dead, 0..10 (default 3; it comes back in CD-ROM mode and needs the mode switch)");

/* scanning */
#define T_RX_DATA0	0x0000		/* RX frames, 48-byte descriptor */
#define T_RX_DATA4	0x0004		/* RX frames, 52-byte descriptor */

/*
 * TX: EP5-OUT, WLAN type 0x0000, 28-byte descriptor followed by the 802.11
 * frame (zt_v_fill_desc has the layout).
 */
#define EP_TX_NUM	5
#define TX_DESC_LEN	28
#define TX_TYPE_DATA	0x0000		/* WLAN type of TX frames (same as RX 0x0000) */

#define T_IPC		0x0100
#define T_FW_WRITE	0x0200
#define T_FW_START	0x0201
#define T_FW_WRITE_LAST	0x0204

#define SUB_FW_START	0x00
#define SUB_FW_READY	0x01
#define SUB_FW_BLOCK	0x02
#define SUB_FW_LAST	0x03
#define SUB_FW_ACK	0x04
#define SUB_RUN		0x05

#define ZT_MAGIC	0x545A		/* "ZT" */

struct zt_tim_req { u8 vif, set; u16 aid; };
struct zt_rc_req { u8 vif, changed, bw, nss; };
#define ZT_FW_STAS	10		/* firmware station table: sta_idx 0-9 */
#define ZT_INJ_PEERS	6		/* of these, for injection: see zt_inj_find() */

struct zt_txmeta;

/*
 * A frame with a host id has two users: the TX path until its USB transfer is
 * done, and the ACK report. Only the later of the two may free it.
 */
#define ZT_HID_TX	0	/* queued or on USB: the TX path holds the frame */
#define ZT_HID_WAIT	1	/* sent, waiting for the report */
#define ZT_HID_ACKED	2	/* reported before the USB completion ran */
#define ZT_HID_FAILED	3
#define ZT_ACK_SAMPLE	(HZ / 10)	/* see zt_v_tx_meta() */
#define ZT_HID_TMO	(6 * HZ)	/* the firmware tries for up to 5 s (BK lifetime) */

struct zt_dev {
	struct usb_device	*udev;
	struct usb_interface	*intf;
	struct ieee80211_hw	*hw;
	struct ieee80211_supported_band	bands[2];	/* 2.4, 5 GHz: see zt_band_init */
	struct mutex		lock;		/* serialises all host->firmware messages */
	bool			alive;		/* cleared on disconnect: no more USB I/O */
	bool			fw_fixed;	/* the image was corrected, zt_fw_fix[] */
	bool			mac_started;	/* between drv_start and drv_stop: RX may go up */
	u8			ep_out;		/* EP8 bulk OUT: control messages */
	u8			ep_in;		/* EP4 bulk IN: everything from the device */
	u8			ep_tx;		/* EP5 bulk OUT: frames */
	u8			*tx;		/* control message buffer */
	u8			*pl;		/* control message body */
	u8			*rx;		/* synchronous receive / kfifo frame buffer */
	u8			*txd;		/* synchronous frame TX buffer */
	u8			*mac;

	/* bulk-IN reads; IPC frames go to rx_fifo for the command waiters */
	struct urb		*rx_urbs[ZT_RX_URBS];
	int			rx_n;
	atomic_t		rx_pending;
	struct completion	rx_done;	/* last in-flight read has completed */
	bool			rx_running;
	struct kfifo		rx_fifo;
	wait_queue_head_t	rx_wait;

	/* heartbeat 0x05c2, or the firmware watchdog resets the device */
	struct delayed_work	hb_work;
	unsigned long		last_hb;
	u32			hb_seq;

	/* a receiver that came up dead, see zt_rx_check() */
	struct delayed_work	rx_watch;
	unsigned long		rx_seen;	/* frames received at the last look */
	u32			rx_revived;	/* resets it took to get it back */
	bool			rx_checking;	/* zt_rx_check() is at work, under lock */


	/* MM_SET_FILTER value, rwnx_send_set_filter formula */
	u32			rx_filter;
	unsigned int		fif_last;
#ifdef ZT9612_DEBUG
	u32			rx_filter_or;	/* debugfs rx_filter_or: extra NXMAC bits */
	u32			desc_dump;	/* debugfs: hex-dump the next N RX descriptors */
	struct miscdevice	misc;	/* /dev/zt9612-N, N from zt_misc_ida */
	char			misc_name[20];
	int			misc_id;
#endif
	struct kref		ref;	/* probe + each open /dev/zt9612-N */

	/* firmware VIF created by add_interface */
	u8			fw_vif_inst;	/* the last one added, for frames without a vif */
	u8			mon_inst;	/* the monitor's VIF, 0xff = none */
	struct ieee80211_vif	*mon_vif;
	struct mac_address	macs[3];	/* what the MAC mask below allows */
	struct work_struct	tick_work;
	u8			tick_left;
	u16			bcn_sn;		/* sequence control of host-sent beacons */
	unsigned long		tick_when;	/* last beacon tick */
	u8			fw_bcn_vif;	/* VIF whose beacon the firmware sends, 0xff = none */
	/* station mode: the AP's firmware sta_idx, for frames without TX metadata */
	u8			sta_idx;
	bool			sta_valid;

	/* .tx and wake_tx_queue only queue; tx_work (process context) sends */
	struct sk_buff_head	txq;
	struct work_struct	tx_work;
	u8			txq_acs;	/* ACs woken since the last tx_work pass */
	spinlock_t		txq_lock;	/* txq_acs */
	/* TX metadata of the frame being built (FUN_140008ec8 sw_txhdr) */
	const struct zt_txmeta	*tx_meta;

	/* vendor TX engine (FUN_140030a04 / FUN_14003120c / FUN_140031854) */
	struct zt_txe		*txe;		/* ZT_TXE_N aggregate controls */
	struct zt_txe		*txe_cur;	/* being filled */
	unsigned long		txe_free;	/* bitmap of idle controls */
	spinlock_t		txe_lock;
	wait_queue_head_t	txe_wait;
	struct usb_anchor	txe_anchor;
	atomic_t		txe_inflight;	/* units submitted, not completed */
	bool			txe_stopped;	/* mac80211 queues stopped by us */

	/* host ids 1..31 for frames that need a firmware confirm (FUN_140009658) */
	spinlock_t		hid_lock;
	struct sk_buff		*hid_skb[32];
	unsigned long		hid_when[32];	/* USB completion time */
	u8			hid_st[32];	/* ZT_HID_* */
	u8			hid_next;

	/* BA sessions started from TX status (none_tx_status), out of irq */
	struct work_struct	ba_work;
	spinlock_t		ba_lock;	/* ba_q, ba_n */
	int			ba_n;
	struct { u8 a1[ETH_ALEN], a2[ETH_ALEN], tid; } ba_q[8];

	/* AP mode: beacon template push and per-interval BC/MC release */
	struct work_struct	bcn_work;
	struct ieee80211_vif	*bcn_vif;
	unsigned long		bcn_map;	/* firmware VIFs that beacon */
	struct hrtimer		bcn_timer;
	u16			bcn_int;	/* TU */

	/* set_tim may be atomic; the vendor sends MM 0x42 non-blocking */
	struct work_struct	tim_work;
	struct work_struct	rc_work;	/* MM 0x106 from .sta_rc_update (atomic) */
	struct zt_rc_req	rc_q[ZT_FW_STAS];	/* latest request per sta_idx */
	u16			rc_pend;	/* sta_idx bitmap, under tim_lock */
	spinlock_t		tim_lock;	/* tim_q ring, rc_q / rc_pend */
	struct zt_tim_req	tim_q[16];
	u8			tim_head, tim_tail;

	/* receivers of injected frames as firmware stations, under lock */
	struct zt_inj {
		u8		mac[ETH_ALEN] __aligned(2);
		u16		rate;		/* rate_config set for it, 0 = none */
		u8		sta;		/* its sta_idx, 0xff = unused */
		bool		vht;
		unsigned long	used;		/* jiffies */
	}			inj[ZT_INJ_PEERS];

	u16			no_cipher;	/* KEY_ADD ciphers this chip refused */

	/* 0x0601: current TX rate_config per firmware sta_idx */
	u16			tx_rate_cfg[10];
	unsigned long		tx_rate_when[10];
	/* 0x020c channel survey, cumulative per channel (ms) */
	spinlock_t		surv_lock;
	struct { u16 freq; s8 noise; u64 time, busy; } surv[64];

	/* statistics (debugfs) */
	unsigned long		tx_frames;
	unsigned long		tx_dropped;
	unsigned long		txq_wakes;
	u32			txe_xfers, txe_units, txe_multi, txe_err;
	u32			ackrep_cnt, bcn_cnt, bcnloss_cnt, rx_multi;
	u32			rx_urb_err, rx_resub_fail;
	s32			rx_last_status;
	/* fcs, decr_err, protected-but-clear, bad decr_type */
	u32			rx_v_drop[4];
	unsigned long		rx_beacons, rx_probe_resp;
	/* WLAN type 0x0000, 0x0004, 0x0100, 0x0300, other */
	unsigned long		rx_type_cnt[5];
	u16			last_other_type;
	u32			ipc_hist[2048];	/* per message id (task << 8 | index) */
};

static void zt_delete(struct kref *ref);

static void zt_v_bcn_work(struct work_struct *w);
static void zt_v_bcn_arm(struct zt_dev *z, bool on);
static void zt_v_bcn_drain(struct zt_dev *z, struct ieee80211_vif *vif);
static void zt_v_rrm_stat(struct zt_dev *z, const u8 *p, int len);
static void zt_v_survey(struct zt_dev *z, const u8 *p, int len);
static enum hrtimer_restart zt_v_bcn_timer(struct hrtimer *t);

/*
 * zt_ind_rx_beacon_loss (FUN_140004860 -> FUN_140017ba0): find the vif whose index
 * matches params[0] and call ieee80211_beacon_loss (FUN_140059eec). The firmware
 * filters the associated BSS's beacons in station mode (measured: 0 of
 * ~50 reach the host in 5 s, all of them in monitor mode), so mac80211 is told
 * the vif is BEACON_FILTER and leaves loss detection to this indication.
 */
struct zt_v_bl {
	u8 idx;
};

/*
 * 0x0203 { u8 vif; u8 below; s8 rssi }: the signal crossed the CFG_RSSI
 * threshold (fw 0x610d972e, hysteresis applied there). Vendor
 * zt_ind_rx_rssi_status FUN_140017c90 -> cqm notify.
 */
struct zt_v_cqm {
	u8 idx;
	bool below;
	s8 rssi;
};

static void zt_v_bcn_loss_iter(void *data, u8 *mac, struct ieee80211_vif *vif);
static void zt_v_csa_iter(void *data, u8 *mac, struct ieee80211_vif *vif);
static void zt_v_cqm_iter(void *data, u8 *mac, struct ieee80211_vif *vif);

static void zt_v_ack_report(struct zt_dev *z, const u8 *p, int len);
static void zt_tx_one_sync(struct zt_dev *z, struct ieee80211_hw *hw, struct sk_buff *skb,
			   bool legacy);
static int zt_v_tx_skb(struct zt_dev *z, struct sk_buff *skb);
static void zt_v_free(struct zt_dev *z, struct ieee80211_hw *hw, struct sk_buff *skb);

static void zt_note_msg(struct zt_dev *z, const u8 *frame, int len);

/*
 * MAC RX filter (MM_SET_FILTER_REQ 0x000e, u32), as the vendor Windows driver
 * computes it in rwnx_send_set_filter (usbwifi_ndis650.sys FUN_140006790).
 * Bit names from the RivieraWaves NXMAC rx control register (rwnx
 * RWNX_MAC80211_NOT_CHANGEABLE macro + the per-flag mapping below).
 */
#define NXMAC_ACCEPT_MULTICAST		BIT(2)
#define NXMAC_ACCEPT_BROADCAST		BIT(3)
#define NXMAC_ACCEPT_OTHER_BSSID	BIT(4)
#define NXMAC_ACCEPT_ERROR_FRAMES	BIT(5)
#define NXMAC_ACCEPT_MY_UNICAST		BIT(7)
#define NXMAC_ACCEPT_PROBE_REQ		BIT(8)
#define NXMAC_ACCEPT_PROBE_RESP		BIT(9)
#define NXMAC_ACCEPT_BEACON		BIT(10)
#define NXMAC_ACCEPT_ALL_BEACON		BIT(13)
#define NXMAC_ACCEPT_OTHER_MGMT		BIT(15)
#define NXMAC_ACCEPT_BA			BIT(17)
#define NXMAC_ACCEPT_PS_POLL		BIT(18)
#define NXMAC_ACCEPT_CONTROL		0x00fb0000	/* BAR BA RTS CTS ACK CF-END other-ctl */
#define NXMAC_ACCEPT_DATA		BIT(24)
#define NXMAC_ACCEPT_Q_DATA		BIT(26)
#define NXMAC_ACCEPT_QOS_NULL		BIT(28)
#define ZT_RX_FILTER_FIXED						\
	(NXMAC_ACCEPT_QOS_NULL | NXMAC_ACCEPT_Q_DATA | NXMAC_ACCEPT_DATA |	\
	 NXMAC_ACCEPT_OTHER_MGMT | NXMAC_ACCEPT_MY_UNICAST |		\
	 NXMAC_ACCEPT_BROADCAST | NXMAC_ACCEPT_BEACON | NXMAC_ACCEPT_PROBE_RESP) /* 0x15008688 */
/* no FIF_FCSFAIL/PLCPFAIL: ACCEPT_ERROR_FRAMES (bit 5) hits a fatal fw assert
 * in the single-buffer upload path (0x610d7b60) -- the 0x7ffffffc crash
 */
#define ZT_SUPPORTED_FILTERS						\
	(FIF_ALLMULTI | FIF_BCN_PRBRESP_PROMISC |			\
	 FIF_CONTROL | FIF_OTHER_BSS | FIF_PSPOLL | FIF_PROBE_REQ)

#ifdef ZT9612_DEBUG
#define ZT_RX_FILTER_OR(z)	((z)->rx_filter_or)
#else
#define ZT_RX_FILTER_OR(z)	0
#endif

static u32 zt_rx_filter(unsigned int fif)
{
	u32 f = ZT_RX_FILTER_FIXED;

	if (fif & FIF_ALLMULTI)
		f |= NXMAC_ACCEPT_MULTICAST;
	if (fif & (FIF_BCN_PRBRESP_PROMISC | FIF_OTHER_BSS))
		f |= NXMAC_ACCEPT_OTHER_BSSID;
	/* control frames are almost all addressed to others: they also need
	 * ACCEPT_UNICAST (bit 6) and, for unsolicited BA, ACCEPT_NOT_EXPECTED_BA
	 * (bit 12) -- both in the fw's own monitor filter 0x7fffffde
	 */
	if (fif & FIF_CONTROL)
		f |= NXMAC_ACCEPT_CONTROL | BIT(6) | BIT(12);
	if (fif & FIF_PSPOLL)
		f |= NXMAC_ACCEPT_PS_POLL;
	if (fif & FIF_PROBE_REQ)
		f |= NXMAC_ACCEPT_PROBE_REQ | NXMAC_ACCEPT_ALL_BEACON;
	/*
	 * mac80211 sets FIF_PROBE_REQ only for a registered listener (hostapd).
	 * Monitors set these two and expect probe requests as well.
	 */
	if (fif & (FIF_BCN_PRBRESP_PROMISC | FIF_OTHER_BSS))
		f |= NXMAC_ACCEPT_PROBE_REQ;
	/* Windows adds BA when the hw advertises AMPDU_AGGREGATION, which the
	 * vendor driver always does; the vendor capture (0x15028688/698) has it.
	 */
	f |= NXMAC_ACCEPT_BA;
	return f;
}

/* ------------------------------------------------------------------ USB I/O */

static u16 zt_xor16(const u8 *p, size_t len)
{
	u16 cs = 0;
	size_t i;

	for (i = 0; i + 1 < len; i += 2)
		cs ^= (u16)p[i] | ((u16)p[i + 1] << 8);
	return cs;
}

static bool msg_trace;
module_param(msg_trace, bool, 0644);
MODULE_PARM_DESC(msg_trace, "log every firmware message sent: id, length and the first 16 parameter bytes (KEY_ADD: first 4 only, never key material; heartbeats skipped)");

/*
 * Firmware messages the driver never sends, whoever asks (debug interfaces
 * included). eFuse is one-time programmable, so a write is permanent:
 *   WR_LOGIC_EFUSE 0x0484, WR_PHYSICAL_EFUSE 0x0488, EFUSE_SET 0x048c
 *   (gated in the firmware only by MP_MODE, fw 0x610fc360)
 *   WR_WIFI_REG 0x0442 / WR_WIFI_MEM 0x044a {u32 addr, u32 len, data} into
 *   the eFuse controller at 0x2000c000, which bypasses that gate
 * plus FORCE_IDLE 0x0300 (the firmware jumps to its parameter) and every form
 * of RRM_CFG_RATE_INFO 0x0500 but the rate of one station.
 */
#define ZT_EFUSE_CTRL		0x2000c000
#define ZT_EFUSE_CTRL_END	0x2000d000

static bool zt_msg_forbidden(const u8 *msg, size_t len)
{
	u32 addr, n;
	u16 id;

	if (len < 8)
		return false;
	id = get_unaligned_le16(msg);
	switch (id) {
	case 0x0484: case 0x0488: case 0x048c:
	case 0x0300:
		return true;
	case 0x0500:	/* only one station's own rate; the other types are untested */
		return len < 8 + 13 || msg[8 + 4] || msg[8 + 3] || msg[8 + 2] >= ZT_FW_STAS;
	case 0x0442: case 0x044a:
		if (len < 16)
			return true;	/* refuse what cannot be checked */
		addr = get_unaligned_le32(msg + 8);
		n = id == 0x0442 ? 4 : min_t(u32, get_unaligned_le32(msg + 12), 16);
		return addr < ZT_EFUSE_CTRL_END && (u64)addr + max_t(u32, n, 1) > ZT_EFUSE_CTRL;
	}
	return false;
}

static int zt_send(struct zt_dev *z, u16 type, const u8 *payload, u16 hlen)
{
	int ret, sent = 0;
	u16 total = 8 + hlen;

	if (!READ_ONCE(z->alive))
		return -ENODEV;
	if (total > MAX_FRAME)
		return -EINVAL;
	if (type == T_IPC && zt_msg_forbidden(payload, hlen)) {
		dev_warn_ratelimited(&z->intf->dev, "refusing firmware message %#06x\n",
				     get_unaligned_le16(payload));
		return -EPERM;
	}
	/* lmac_msg { u16 id; u16 dest; u16 src; u16 param_len; params } */
	if (msg_trace && type == T_IPC && hlen >= 8 &&
	    get_unaligned_le16(payload) != 0x05c2) {
		u16 id = get_unaligned_le16(payload);
		/* KEY_ADD: only { vif, sta_idx, key_idx, key_len }, never the key */
		int show = min_t(int, hlen - 8, id == 0x0024 ? 4 : 16);

		dev_info(&z->intf->dev, "msg %#06x len %u: %*ph\n", id,
			 get_unaligned_le16(payload + 6), show, payload + 8);
	}

	memcpy(z->tx, "WLAN", 4);
	z->tx[4] = hlen & 0xff;
	z->tx[5] = hlen >> 8;
	z->tx[6] = type & 0xff;
	z->tx[7] = type >> 8;
	if (hlen)
		memcpy(z->tx + 8, payload, hlen);

	ret = usb_bulk_msg(z->udev, usb_sndbulkpipe(z->udev, z->ep_out),
			   z->tx, total, &sent, 2000);
	if (ret)
		dev_err(&z->intf->dev, "bulk OUT failed (%d)\n", ret);
	return ret;
}

static int zt_recv(struct zt_dev *z, u16 *type, int *len, int timeout_ms)
{
	int ret, got = 0;

	if (!READ_ONCE(z->alive))
		return -ENODEV;
	ret = usb_bulk_msg(z->udev, usb_rcvbulkpipe(z->udev, z->ep_in),
			   z->rx, ZT_RX_BUF_SIZE, &got, timeout_ms);
	if (ret)
		return ret;
	if (got < 8 || memcmp(z->rx, "WLAN", 4))
		return -EPROTO;
	*len = got;
	*type = (u16)z->rx[6] | ((u16)z->rx[7] << 8);
	if (*type == T_IPC)
		zt_note_msg(z, z->rx, got);
	return 0;
}

/* ------------------------------------------------------------------ heartbeat */

static void zt_heartbeat(struct zt_dev *z)
{
	struct timespec64 ts;
	struct tm tm;
	char stamp[24];
	u8 pl[8 + 4 + 24];
	u16 slen;

	ktime_get_real_ts64(&ts);
	time64_to_tm(ts.tv_sec, 0, &tm);
	scnprintf(stamp, sizeof(stamp), "%04d-%02d-%02d_%02d-%02d-%02d",
		  (int)(tm.tm_year + 1900), (int)(tm.tm_mon + 1), (int)tm.tm_mday,
		  (int)tm.tm_hour, (int)tm.tm_min, (int)tm.tm_sec);
	slen = strlen(stamp) + 1;

	put_unaligned_le16(0x05C2, pl + 0);
	put_unaligned_le16(0x05C2 >> 10, pl + 2);	/* dest = task 1, as captured */
	put_unaligned_le16(100, pl + 4);
	put_unaligned_le16(4 + slen, pl + 6);
	put_unaligned_le32(z->hb_seq++, pl + 8);	/* vendor: incrementing sequence */
	memcpy(pl + 12, stamp, slen);

	if (!zt_send(z, T_IPC, pl, 8 + 4 + slen))
		z->last_hb = jiffies;
}

static void zt_hb_work(struct work_struct *w)
{
	struct zt_dev *z = container_of(to_delayed_work(w), struct zt_dev, hb_work);

	if (!READ_ONCE(z->alive))
		return;
	mutex_lock(&z->lock);
	if (READ_ONCE(z->alive) && z->rx_running)
		zt_heartbeat(z);
	mutex_unlock(&z->lock);
	if (READ_ONCE(z->alive))
		schedule_delayed_work(&z->hb_work, msecs_to_jiffies(HB_INTERVAL_MS));
}

/* ------------------------------------------------------------------ IPC commands */

static int zt_cmd(struct zt_dev *z, u16 id, const u8 *params, u16 plen,
		  int want_cfm, int timeout_ms, u8 *resp, u16 resp_max, u16 *resp_len)
{
	u8 *msg = z->pl;
	unsigned long end;
	int ret;

	put_unaligned_le16(id, msg + 0);
	/*
	 * dest_id must equal the task field of the message id (id >> 10):
	 * MM messages (0x00xx) go to task 0, vendor 0x050e and heartbeat 0x05c2
	 * to task 1.
	 */
	put_unaligned_le16(id >> 10, msg + 2);
	put_unaligned_le16(100, msg + 4);
	put_unaligned_le16(plen, msg + 6);
	if (plen && params)
		memcpy(msg + 8, params, plen);

	ret = zt_send(z, T_IPC, msg, 8 + plen);
	if (ret)
		return ret;
	if (want_cfm < 0)
		return 0;

	end = jiffies + msecs_to_jiffies(timeout_ms);
	while (time_before(jiffies, end)) {
		u16 type = 0;
		int len = 0;

		if (time_after(jiffies, z->last_hb + msecs_to_jiffies(HB_INTERVAL_MS)))
			zt_heartbeat(z);

		if (zt_recv(z, &type, &len, 100))
			continue;
		if (type != T_IPC || len < 8)
			continue;
		if (get_unaligned_le16(z->rx + 8) != (u16)want_cfm)
			continue;
		if (resp && resp_len) {
			u16 rl = (len >= 16) ? get_unaligned_le16(z->rx + 14) : 0;

			/* the length is the device's word: bound it by the frame and resp */
			rl = min3(rl, (u16)(len - 16), resp_max);
			if (rl)
				memcpy(resp, z->rx + 16, rl);
			*resp_len = rl;
		}
		return 0;
	}
	dev_warn(&z->intf->dev, "timeout waiting for cfm %#06x\n", want_cfm);
	return -ETIMEDOUT;
}

/*
 * Once the RX URBs run, a synchronous read would race them for the same IN
 * endpoint, so commands take their confirm from the kfifo the URBs fill.
 */
/*
 * Take one complete frame (u16 length + frame, see zt_rx_complete) into z->rx.
 * The URB callback writes the length and the frame with two kfifo_in() calls,
 * so a frame is only taken once all of it is there. -EAGAIN: none complete yet.
 */
static int zt_kfifo_pop(struct zt_dev *z, u16 *type, int *len)
{
	u8 hdr[2];
	u16 flen;

	if (kfifo_out_peek(&z->rx_fifo, hdr, 2) != 2)
		return -EAGAIN;
	flen = get_unaligned_le16(hdr);
	if (flen < 8 || flen > ZT_RX_MAX_FRAME) {
		kfifo_skip_count(&z->rx_fifo, 2);	/* garbage length, resync */
		return -EINVAL;
	}
	if (kfifo_len(&z->rx_fifo) < 2 + flen)
		return -EAGAIN;
	kfifo_skip_count(&z->rx_fifo, 2);
	if (kfifo_out(&z->rx_fifo, z->rx, flen) != flen)
		return -EINVAL;
	*len = flen;
	*type = get_unaligned_le16(z->rx + 6);
	return 0;
}

static int zt_kfifo_recv(struct zt_dev *z, u16 *type, int *len, int timeout_ms)
{
	unsigned long end = jiffies + msecs_to_jiffies(timeout_ms);

	while (time_before(jiffies, end)) {
		int r = zt_kfifo_pop(z, type, len);

		if (!r)
			return 0;
		if (r == -EAGAIN)
			usleep_range(100, 300);	/* a CFM takes well under 1 ms */
	}
	return -ETIMEDOUT;
}

/*
 * Before a command: drop the complete frames still queued (CFMs of non-blocking
 * messages, late CFMs of timed-out ones, indications nobody waits for), so a
 * stale CFM with the same id cannot answer this command and the fifo has room.
 */
static void zt_kfifo_flush(struct zt_dev *z)
{
	u16 type;
	int len, n = 0;

	while (zt_kfifo_pop(z, &type, &len) != -EAGAIN)
		n++;
	if (n)
		dev_dbg(&z->intf->dev, "ipc: dropped %d stale frame(s)\n", n);
}

static bool zt_msg_idles(u16 id);
static void zt_rx_check(struct zt_dev *z);

static int zt_cmd_fifo(struct zt_dev *z, u16 id, const u8 *params, u16 plen,
		       int want_cfm, int timeout_ms)
{
	u8 *msg = z->pl;
	unsigned long end;
	int ret;

	put_unaligned_le16(id, msg + 0);
	put_unaligned_le16(id >> 10, msg + 2);	/* dest = task field, see zt_cmd */
	put_unaligned_le16(100, msg + 4);
	put_unaligned_le16(plen, msg + 6);
	if (plen && params)
		memcpy(msg + 8, params, plen);

	if (want_cfm >= 0)
		zt_kfifo_flush(z);
	ret = zt_send(z, T_IPC, msg, 8 + plen);
	if (ret)
		return ret;
	if (want_cfm < 0)
		return 0;

	end = jiffies + msecs_to_jiffies(timeout_ms);
	while (time_before(jiffies, end)) {
		u16 type = 0;
		int len = 0;

		if (time_after(jiffies, z->last_hb + msecs_to_jiffies(HB_INTERVAL_MS)))
			zt_heartbeat(z);

		if (zt_kfifo_recv(z, &type, &len, 50))
			continue;
		if (type != T_IPC || len < 8)
			continue;
		if (get_unaligned_le16(z->rx + 8) != (u16)want_cfm)
			continue;
		if (zt_msg_idles(id))
			zt_rx_check(z);
		return 0;
	}
	dev_warn(&z->intf->dev, "scan: timeout waiting for cfm %#06x\n", want_cfm);
	return -ETIMEDOUT;
}

/*
 * As zt_cmd_fifo(), but copies the CFM payload back to resp (STA_ADD returns
 * sta_idx / pm_state / status there). Frame layout: z->rx = WLAN header (8) +
 * lmac_msg { id @8, dest @10, src @12, param_len @14 } + payload @16.
 */
static int zt_cmd_fifo_resp(struct zt_dev *z, u16 id, const u8 *params, u16 plen,
			    int want_cfm, int timeout_ms, u8 *resp, u16 resp_max,
			    u16 *resp_len)
{
	u8 *msg = z->pl;
	unsigned long end;
	int ret;

	put_unaligned_le16(id, msg + 0);
	put_unaligned_le16(id >> 10, msg + 2);	/* dest = task field, see zt_cmd */
	put_unaligned_le16(100, msg + 4);
	put_unaligned_le16(plen, msg + 6);
	if (plen && params)
		memcpy(msg + 8, params, plen);

	if (want_cfm >= 0)
		zt_kfifo_flush(z);
	ret = zt_send(z, T_IPC, msg, 8 + plen);
	if (ret)
		return ret;
	if (want_cfm < 0)
		return 0;

	end = jiffies + msecs_to_jiffies(timeout_ms);
	while (time_before(jiffies, end)) {
		u16 type = 0;
		int len = 0;

		if (time_after(jiffies, z->last_hb + msecs_to_jiffies(HB_INTERVAL_MS)))
			zt_heartbeat(z);

		if (zt_kfifo_recv(z, &type, &len, 50))
			continue;
		if (type != T_IPC || len < 8)
			continue;
		if (get_unaligned_le16(z->rx + 8) != (u16)want_cfm)
			continue;
		if (resp && resp_len) {
			u16 rl = (len >= 16) ? get_unaligned_le16(z->rx + 14) : 0;

			/* the length is the device's word: bound it by the frame and resp */
			rl = min3(rl, (u16)(len - 16), resp_max);
			if (rl)
				memcpy(resp, z->rx + 16, rl);
			*resp_len = rl;
		}
		if (zt_msg_idles(id))
			zt_rx_check(z);
		return 0;
	}
	dev_warn(&z->intf->dev, "sta: timeout waiting for cfm %#06x\n", want_cfm);
	return -ETIMEDOUT;
}

#define ZT_FW_PLL_TEMP	0x610f8368	/* s32, temperature at the last PLL lock */

static int zt_init_mem_write32(struct zt_dev *z, u32 addr, u32 v)
{
	u8 b[12];			/* the firmware takes at most 16 data bytes */

	put_unaligned_le32(addr, b);
	put_unaligned_le32(4, b + 4);
	put_unaligned_le32(v, b + 8);
	return zt_cmd(z, 0x044a, b, sizeof(b), 0x044b, 1000, NULL, 0, NULL);
}

/*
 * The receiver is off while the MAC is idle, and now and then it is dead when it
 * comes on again: both chains deliver only zero samples and nothing is received,
 * not even noise, although the firmware answers as usual. In some starts that is
 * one time in five, in most it is never. Such a receiver stays dead until the
 * next reset, so reset it (the pulse of the firmware's own 0x610ef068) until
 * there are samples. One dead receiver ignored 20 pulses and came back with the
 * next channel change, so every fourth time take the MAC to idle and back.
 */
#define ZT_REG_RX_IQ0	0x20001360	/* the sample now at the input, chain 0 */
#define ZT_REG_RX_IQ1	0x20001660	/* chain 1 */
#define ZT_REG_RX_RESET	0x26940018
#define ZT_REG_MAC_STATE 0x26b00038	/* [3:0]: 0 idle, 2 doze, 3 active */

static int zt_reg_read(struct zt_dev *z, u32 addr, u32 *v)
{
	u8 b[4], resp[16];
	u16 rl = 0;
	int ret;

	put_unaligned_le32(addr, b);
	ret = zt_cmd_fifo_resp(z, 0x0440, b, sizeof(b), 0x0441, 200, resp, sizeof(resp), &rl);
	if (ret)
		return ret;
	if (rl < 9 || resp[0])		/* { u8 status; u32 len; u32 value } */
		return -EIO;
	*v = get_unaligned_le32(resp + 5);
	return 0;
}

static int zt_reg_write(struct zt_dev *z, u32 addr, u32 v)
{
	u8 b[12];

	put_unaligned_le32(addr, b);
	put_unaligned_le32(4, b + 4);
	put_unaligned_le32(v, b + 8);
	return zt_cmd_fifo(z, 0x0442, b, sizeof(b), 0x0443, 200);
}

/* 1: samples, or the receiver is off; 0: dead; < 0: no answer. Call with z->lock. */
static int zt_rx_alive(struct zt_dev *z)
{
	u32 v;
	int i, ret;

	/* several looks: transmitting also stops the samples, for some ms at most */
	for (i = 0; i < 6; i++) {
		if (i)
			usleep_range(1000, 1500);
		ret = zt_reg_read(z, ZT_REG_RX_IQ0, &v);
		if (!ret && !v)
			ret = zt_reg_read(z, ZT_REG_RX_IQ1, &v);
		if (ret)
			return ret;
		if (v)
			return 1;
		ret = zt_reg_read(z, ZT_REG_MAC_STATE, &v);
		if (ret)
			return ret;
		if ((v & 0xf) != 3)
			return 1;
	}
	return 0;
}

static void zt_rx_check(struct zt_dev *z)
{
	static const u8 on = 0, idle = 1;
	int i, ret;

	if (z->rx_checking)		/* called from its own SET_IDLE below */
		return;
	z->rx_checking = true;
	for (i = 1; i <= 20; i++) {
		if (zt_rx_alive(z))
			goto out;
		if (!z->rx_revived++)
			dev_info(&z->intf->dev, "the receiver came up dead, resetting it\n");
		if (i % 4) {
			ret = zt_reg_write(z, ZT_REG_RX_RESET, 0x11);
			if (!ret)
				ret = zt_reg_write(z, ZT_REG_RX_RESET, 0);
		} else {
			zt_cmd_fifo(z, 0x0022, &idle, 1, 0x0023, 1000);
			ret = zt_cmd_fifo(z, 0x0022, &on, 1, 0x0023, 1000);
		}
		if (ret)
			goto out;
	}
	if (!zt_rx_alive(z))
		dev_warn_ratelimited(&z->intf->dev, "the receiver stays dead\n");
out:
	z->rx_checking = false;
}

/* The messages for which the firmware takes the MAC to idle and back (0x610da206) */
static bool zt_msg_idles(u16 id)
{
	switch (id) {
	case 0x0006: case 0x0008: case 0x000e: case 0x0010: case 0x0012: case 0x0014:
	case 0x0016: case 0x0018: case 0x001c: case 0x001e: case 0x0020:
	case 0x0022:	/* SET_IDLE itself */
	case 0x0028: case 0x002e:
		return true;
	}
	return false;
}

/*
 * The firmware also resets the receiver by itself (handler of a PHY error,
 * 0x610ef216), and some messages are not waited for: look again whenever no
 * frame has arrived for a while.
 */
#define ZT_RX_WATCH	(HZ / 4)

static void zt_rx_watch(struct work_struct *w)
{
	struct zt_dev *z = container_of(to_delayed_work(w), struct zt_dev, rx_watch);
	unsigned long seen = READ_ONCE(z->rx_type_cnt[0]) + READ_ONCE(z->rx_type_cnt[1]);

	if (!READ_ONCE(z->alive) || !READ_ONCE(z->mac_started))
		return;
	if (seen == z->rx_seen && !(z->hw->conf.flags & IEEE80211_CONF_IDLE)) {
		mutex_lock(&z->lock);
		zt_rx_check(z);
		mutex_unlock(&z->lock);
	}
	z->rx_seen = seen;
	schedule_delayed_work(&z->rx_watch, ZT_RX_WATCH);
}

static int zt_run_init_once(struct zt_dev *z)
{
	static const u8 zeros13[13];
	static const u8 five_e[4][12] = {
		{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x01, 0x07 },
		{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02, 0x01, 0x02 },
		{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x5e, 0x00, 0x02, 0x01, 0x02 },
		{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x2f, 0x00, 0x02, 0x01, 0x01 },
	};
	u8 resp[64];
	u16 rlen = 0;
	u8 one = 1, zero = 0;
	int i, ret;

	dev_dbg(&z->intf->dev, "IPC init sequence\n");

	/* MM_RESET: right after RUN the firmware may not take commands yet; retry 3 times */
	for (i = 0; i < 3; i++) {
		if (!zt_cmd(z, 0x0000, NULL, 0, 0x0001, 3000, NULL, 0, NULL))
			break;
		dev_warn(&z->intf->dev, "MM_RESET no cfm, retry %d/3\n", i + 1);
		msleep(200);
	}
	if (i == 3) {
		dev_err(&z->intf->dev, "firmware not answering MM_RESET\n");
		return -ETIMEDOUT;
	}
	ret = zt_cmd(z, 0x0004, NULL, 0, 0x0005, 3000, NULL, 0, NULL);
	if (ret)
		return ret;

	zt_cmd(z, 0x0102, &zero, 1, 0x0103, 3000, NULL, 0, NULL);
	zt_cmd(z, 0x010a, &zero, 1, 0x010b, 3000, NULL, 0, NULL);
	zt_cmd(z, 0x0112, &zero, 1, -1, 300, NULL, 0, NULL);

	rlen = 0;
	if (!zt_cmd(z, 0x0100, &zero, 1, 0x0101, 3000, resp, sizeof(resp), &rlen) && rlen >= 7) {
		/* 0x0101 parameters: { u8 status; u8 mac[6]; } (plen 7) */
		dev_dbg(&z->intf->dev, "fw 0x0101: status=%u mac=%pM\n",
			resp[0], resp + 1);
		memcpy(z->mac, resp + 1, 6);
		dev_info(&z->intf->dev, "MAC = %pM\n", z->mac);
	} else {
		eth_random_addr(z->mac);
		dev_warn(&z->intf->dev, "no MAC from fw, using random %pM\n", z->mac);
	}

	/*
	 * MM_START locks the baseband PLL again only when the temperature is more
	 * than 19 degrees away from the last one, 40 after a download. At 50 or so
	 * it keeps the lock of the boot loader, and now and then reception is then
	 * 11..15 dB weaker until the next download. Always have it lock again.
	 */
	if (z->fw_fixed)
		zt_init_mem_write32(z, ZT_FW_PLL_TEMP, 1000);

	dev_dbg(&z->intf->dev, "MM_START_REQ (rf init, waiting ~6.5s, longer when calibrating carefully)\n");
	ret = zt_cmd(z, 0x0002, zeros13, sizeof(zeros13), 0x0003, 60000, NULL, 0, NULL);
	if (ret) {
		dev_err(&z->intf->dev, "MM_START_CFM not received\n");
		return ret;
	}
	dev_dbg(&z->intf->dev, "MM_START_CFM received (firmware up)\n");

	for (i = 0; i < 4; i++)
		zt_cmd(z, 0x050E, five_e[i], sizeof(five_e[i]), -1, 0, NULL, 0, NULL);
	msleep(50);

	zt_cmd(z, 0x0022, &one, 1, 0x0023, 3000, NULL, 0, NULL);
	dev_dbg(&z->intf->dev, "init done, firmware running\n");
	return 0;
}

/*
 * The firmware calibrates the radio in the first MM_START only (0x610da170:
 * it skips the PHY/RF init once the byte at ZT_FW_PHY_DONE is set) and reports
 * no errors. The results show them:
 * - LO leakage, 40 {I, Q} pairs: a dead receive path (see zt_fw_fix) reads as
 *   power 0, the "best" value, so the search stays at its first code: {0, 0};
 * - RC code: ZT_CAL_RC_NONE when the search found no bracket. That also happens
 *   with a live receive path, so zt_fw_fix does not replace this check.
 * Of 74 recorded starts 11 had one or both. The others had no {0, 0} pair and
 * an RC code of 2 to 6.
 */
#define ZT_FW_PHY_DONE	0x610f84b0
#define ZT_FW_CAL_LOFT	0x610fc000
#define ZT_CAL_LOFT_N	40
#define ZT_CAL_BAD_REPEATS	20	/* seen: 0..1 in a good start, 166 and up in a bad one */
#define ZT_FW_CAL_RC	0x610fc2d0
#define ZT_CAL_RC_NONE	16
#define ZT_FW_REPEATS	0x610f7ff0	/* counted by zt_fw_fix[] */
#define ZT_FW_STRONGEST	0x610f7ff8	/* take the strongest of several readings */

static int zt_init_mem_read(struct zt_dev *z, u32 addr, u8 *d, u8 n)
{
	u8 b[8], r[5 + 48];		/* CFM { u8 0; le32 len; data } */
	u16 rl = 0;
	int ret;

	if (n > sizeof(r) - 5)
		return -EINVAL;
	put_unaligned_le32(addr, b);
	put_unaligned_le32(n, b + 4);
	ret = zt_cmd(z, 0x0448, b, sizeof(b), 0x0449, 1000, r, 5 + n, &rl);
	if (ret)
		return ret;
	if (rl < 5 + n)
		return -EIO;
	memcpy(d, r + 5, n);
	return 0;
}

/* 0: calibrated, 1: a calibration failed, < 0: could not tell */
static int zt_cal_failed(struct zt_dev *z)
{
	u8 b[48], rc;
	u8 rep[4] = {};
	int i, j, ret, zero = 0;

	ret = zt_init_mem_read(z, ZT_FW_CAL_RC, &rc, 1);
	for (i = 0; !ret && i < ZT_CAL_LOFT_N; i += 8) {
		ret = zt_init_mem_read(z, ZT_FW_CAL_LOFT + 6 * i, b, sizeof(b));
		for (j = 0; !ret && j < sizeof(b); j += 6)
			zero += !b[j] && !b[j + 1];
	}
	if (ret)
		return ret;
	if (z->fw_fixed)
		zt_init_mem_read(z, ZT_FW_REPEATS, rep, sizeof(rep));
	dev_dbg(&z->intf->dev,
		"calibration: RC code %u, %d empty LO leakage results, %u readings repeated\n",
		rc, zero, get_unaligned_le32(rep));
	return zero || rc == ZT_CAL_RC_NONE;
}

/* have the next MM_START run the PHY/RF init and the calibration again */
static int zt_cal_rearm(struct zt_dev *z)
{
	u8 b[9] = {};

	put_unaligned_le32(ZT_FW_PHY_DONE, b);
	put_unaligned_le32(1, b + 4);
	return zt_cmd(z, 0x044a, b, sizeof(b), 0x044b, 1000, NULL, 0, NULL);
}

static int zt_run_init(struct zt_dev *z)
{
	int max = clamp(cal_retry, 0, 5), try, ret, bad;
	u8 rep[4];

	for (try = 0; ; try++) {
		ret = zt_run_init_once(z);
		if (ret)
			return ret;
		if (!try && max && z->fw_fixed &&
		    !zt_init_mem_read(z, ZT_FW_REPEATS, rep, sizeof(rep)) &&
		    get_unaligned_le32(rep) > ZT_CAL_BAD_REPEATS) {
			/*
			 * A bad start: some readings are also too weak without
			 * being zero, and leave wrong results that cannot be
			 * told from good ones. Calibrate again, carefully.
			 */
			dev_info(&z->intf->dev,
				 "unsteady radio calibration, repeating it with more readings (about 17 s)\n");
			if (!zt_init_mem_write32(z, ZT_FW_REPEATS, 0) &&
			    !zt_init_mem_write32(z, ZT_FW_STRONGEST, 63) &&
			    !zt_cal_rearm(z))
				continue;
		}
		bad = zt_cal_failed(z);
		if (bad <= 0 || try >= max)
			break;
		dev_info(&z->intf->dev, "radio calibration failed, repeating it (%d/%d)\n",
			 try + 1, max);
		if (zt_cal_rearm(z))
			break;
	}
	if (bad < 0)
		dev_warn(&z->intf->dev, "calibration results not readable: %d\n", bad);
	else if (bad)
		dev_warn(&z->intf->dev,
			 "radio calibration still failing, continuing with its results\n");
	else if (try)
		dev_info(&z->intf->dev, "radio calibrated after %d repeat(s)\n", try);
	return 0;
}

/*
 * Whether the receiver now and then comes up dead (zt_rx_check) is settled when
 * the firmware is loaded: in some starts it is one time in five to ten, in the
 * others never, and nothing short of a new load changes it. Resetting the
 * receiver each time keeps such a start going, but frames are lost. So try it
 * out before registering, and restart the chip if it fails once.
 */
#define ZT_RX_TRIES	40		/* misses a rate of 1 in 10 in 1.5% */
#define ZT_REG_CHIP_RESET 0x2001c408

static DEFINE_MUTEX(zt_rx_lock);
static struct { u8 mac[ETH_ALEN] __aligned(2); u8 n; } zt_rx_restarts[8];	/* survives the replug */

/* the number of dead switch-ons, ends at the first; the MAC is idle again after it */
static int zt_rx_trial(struct zt_dev *z)
{
	static const u8 on = 0, idle = 1;
	int i, dead = 0;

	mutex_lock(&z->lock);
	z->rx_checking = true;		/* do not repair it here */
	for (i = 0; i < ZT_RX_TRIES && !dead; i++) {
		if (zt_cmd_fifo(z, 0x0022, &on, 1, 0x0023, 1000))
			break;
		dead = !zt_rx_alive(z);
		if (zt_cmd_fifo(z, 0x0022, &idle, 1, 0x0023, 1000))
			break;
	}
	z->rx_checking = false;
	mutex_unlock(&z->lock);
	dev_dbg(&z->intf->dev, "receiver switched on %d times, dead %d\n", i, dead);
	return dead;
}

/* true: the chip was restarted and leaves the bus, give up this probe */
static bool zt_rx_restart(struct zt_dev *z)
{
	int max = clamp(rx_retry, 0, 10), i, k = -1, n;
	bool dead;

	if (!max)
		return false;
	dead = zt_rx_trial(z);
	mutex_lock(&zt_rx_lock);
	for (i = 0; i < ARRAY_SIZE(zt_rx_restarts); i++) {
		if (zt_rx_restarts[i].n && ether_addr_equal(zt_rx_restarts[i].mac, z->mac)) {
			k = i;
			break;
		}
		if (k < 0 && !zt_rx_restarts[i].n)
			k = i;
	}
	n = k < 0 ? max : zt_rx_restarts[k].n;	/* no room: do not risk an endless loop */
	if (k >= 0) {
		zt_rx_restarts[k].n = dead && n < max ? n + 1 : 0;
		ether_addr_copy(zt_rx_restarts[k].mac, z->mac);
	}
	mutex_unlock(&zt_rx_lock);

	if (!dead) {
		if (n && k >= 0)
			dev_info(&z->intf->dev, "receiver good after %d restart(s)\n", n);
		return false;
	}
	if (n >= max) {
		dev_warn(&z->intf->dev,
			 "the receiver still comes up dead at times, continuing; frames may be lost\n");
		return false;
	}
	dev_info(&z->intf->dev,
		 "the receiver comes up dead at times, restarting the adapter (%d/%d); it returns in CD-ROM mode\n",
		 n + 1, max);
	mutex_lock(&z->lock);
	{
		u8 b[12];

		put_unaligned_le32(ZT_REG_CHIP_RESET, b);
		put_unaligned_le32(4, b + 4);
		put_unaligned_le32(1, b + 8);
		i = zt_cmd_fifo(z, 0x0442, b, sizeof(b), -1, 0);
	}
	mutex_unlock(&z->lock);
	return !i;
}

/* ------------------------------------------------------------------ firmware download */

static int zt_wait_fw_ack(struct zt_dev *z, u8 want_sub, int timeout_ms)
{
	unsigned long end = jiffies + msecs_to_jiffies(timeout_ms);
	u16 type = 0;
	int l = 0;

	while (time_before(jiffies, end)) {
		if (zt_recv(z, &type, &l, 100))
			continue;
		if (type == T_FW_WRITE && l > 8 && z->rx[8] == want_sub)
			return 0;
	}
	return -ETIMEDOUT;
}

static int zt_write_blocks(struct zt_dev *z, u32 addr, const u8 *data, u32 len)
{
	u32 nblk = (len + ZT_BLOCK_SIZE - 1) / ZT_BLOCK_SIZE;
	u16 cs = zt_xor16(data, len);
	u32 i;
	int ret;

	for (i = 0; i < nblk; i++) {
		u32 off = i * ZT_BLOCK_SIZE;
		u32 blen = min_t(u32, ZT_BLOCK_SIZE, len - off);

		if (i == nblk - 1) {
			z->pl[0] = SUB_FW_LAST;
			put_unaligned_le32(addr, z->pl + 1);
			put_unaligned_le16(cs, z->pl + 5);
			put_unaligned_le32(off, z->pl + 7);
			put_unaligned_le16((u16)blen, z->pl + 11);
			memset(z->pl + 13, 0, 3);
			memcpy(z->pl + 16, data + off, blen);
			ret = zt_send(z, T_FW_WRITE_LAST, z->pl, 16 + blen);
			if (ret)
				return ret;
			ret = zt_wait_fw_ack(z, SUB_FW_ACK, 2000);
			if (ret) {
				dev_warn(&z->intf->dev, "no ack for %#010x\n", addr);
				return ret;
			}
		} else {
			z->pl[0] = SUB_FW_BLOCK;
			put_unaligned_le32(addr, z->pl + 1);
			put_unaligned_le32(off, z->pl + 5);
			put_unaligned_le16((u16)blen, z->pl + 9);
			z->pl[11] = 0;
			memcpy(z->pl + 12, data + off, blen);
			ret = zt_send(z, T_FW_WRITE, z->pl, 12 + blen);
			if (ret)
				return ret;
		}
	}
	dev_dbg(&z->intf->dev, "wrote addr=%#010x len=%u (%u blocks) cs=%#06x\n",
		addr, len, nblk, cs);
	return 0;
}

/*
 * Calibration fault in the vendor firmware: it resets the baseband (0x610de884)
 * before each tone, and in some starts a few percent of the resets leave the
 * receive path dead until the next one. The tone detector then reads I = Q = 0,
 * which the firmware takes for the lowest power, so a search ends on a wrong
 * value. zt_fw_fix[] repeats the reset and the reading. A reading can also be
 * far too weak instead; the RC code search, which gives up on one such reading,
 * gets the median of nine measurements. Source and details:
 * firmware/detector-fix.S.
 */
#define ZT_FW_CRC	0xd8e70840	/* zt9612_fw.bin, 219076 bytes */
#define ZT_FW_KEY	0xbe9c9aa9	/* the image is XORed with this word */
#define ZT_FW_MAIN	(0x610d0000 - 0x4000)	/* run address of section offset 0 */
#define ZT_FW_HOOK	0x610deb32
#define ZT_FW_FIX	0x610f7f40
#define ZT_FW_MEDIAN	0x610f7e90	/* also unused padding */

static const u8 zt_fw_hook[] = { 0x6f, 0x90, 0xe1, 0x40 };	/* j ZT_FW_FIX */
static const u8 zt_fw_fix[] = {
	0x37, 0x57, 0x00, 0x20, 0x93, 0x07, 0x47, 0x94, 0x91, 0x45, 0x72, 0x46,
	0x19, 0x45, 0x63, 0x14, 0xa6, 0x00, 0xe1, 0x17, 0x89, 0x45, 0x01, 0x45,
	0x90, 0x43, 0x12, 0x06, 0x93, 0x56, 0xf6, 0x41, 0x35, 0x8e, 0x63, 0x73,
	0xc5, 0x00, 0x32, 0x85, 0x91, 0x07, 0xfd, 0x15, 0xf5, 0xf5, 0x83, 0x25,
	0x47, 0x94, 0x03, 0x26, 0x87, 0x94, 0x83, 0x26, 0xc7, 0x94, 0x03, 0x27,
	0x07, 0x95, 0xd1, 0x8d, 0xd9, 0x8e, 0x92, 0x05, 0x92, 0x06, 0xb7, 0x87,
	0x0f, 0x61, 0x93, 0x87, 0x07, 0xff, 0xd8, 0x43, 0x41, 0x46, 0x63, 0x72,
	0xc7, 0x04, 0x91, 0xc1, 0x81, 0xea, 0x90, 0x43, 0x93, 0x56, 0x06, 0x01,
	0x9d, 0xea, 0x05, 0x06, 0x90, 0xc3, 0x31, 0xa8, 0x90, 0x47, 0x15, 0xc6,
	0xd0, 0x47, 0x63, 0x74, 0xa6, 0x00, 0xc8, 0xc7, 0x2a, 0x86, 0x95, 0x46,
	0x63, 0x65, 0xd7, 0x00, 0x05, 0x82, 0x63, 0x7c, 0xc5, 0x00, 0x03, 0xa6,
	0xc7, 0xff, 0x05, 0x06, 0x23, 0xae, 0xc7, 0xfe, 0x05, 0x07, 0xd8, 0xc3,
	0x8c, 0x47, 0x6f, 0xf0, 0xff, 0xeb, 0x23, 0xa2, 0x07, 0x00, 0x23, 0xa6,
	0x07, 0x00, 0x01, 0x45, 0x6f, 0x60, 0x5e, 0xb8,
};

static const u8 zt_fw_median[] = {
	0x01, 0x45, 0xef, 0x60, 0x1e, 0xc6, 0xf5, 0x46, 0x33, 0x06, 0xd6, 0x02,
	0x6d, 0x8e, 0x7d, 0x16, 0xe3, 0x5f, 0x06, 0xfe, 0xef, 0x60, 0x1e, 0x9e,
	0x6f, 0x60, 0xfe, 0xc6, 0x39, 0x71, 0x06, 0xde, 0x22, 0xdc, 0x26, 0xda,
	0xae, 0x84, 0x01, 0x44, 0x01, 0x45, 0xa6, 0x85, 0xef, 0x90, 0x3e, 0xe9,
	0x93, 0x17, 0x24, 0x00, 0x8a, 0x97, 0x63, 0x89, 0x27, 0x00, 0x03, 0xa7,
	0xc7, 0xff, 0x63, 0x75, 0xe5, 0x00, 0x98, 0xc3, 0xf1, 0x17, 0xc5, 0xbf,
	0x88, 0xc3, 0x05, 0x04, 0x25, 0x47, 0xe3, 0x1d, 0xe4, 0xfc, 0x42, 0x45,
	0xf2, 0x50, 0x62, 0x54, 0xd2, 0x54, 0x21, 0x61, 0x82, 0x80,
};

/* the three calls of the RC ratio measurement, now jal rc_median */
static const struct {
	u32 addr;
	u8 jal[4];
} zt_fw_rc[] = {
	{ 0x610e1e68, { 0xef, 0x60, 0x41, 0x04 } },
	{ 0x610e1e72, { 0xef, 0x60, 0xa1, 0x03 } },
	{ 0x610e1ef0, { 0xef, 0x50, 0xd1, 0x7b } },
};

static void zt_fw_put(u8 *sec, u32 addr, const u8 *p, u32 n)
{
	u32 i, o = addr - ZT_FW_MAIN;

	for (i = 0; i < n; i++)
		sec[o + i] = p[i] ^ (u8)(ZT_FW_KEY >> (8 * ((o + i) & 3)));
}

/*
 * firmware/reply-queue.S: the confirmation of a single frame calls a function that
 * only returns (0x610d3d28); now it empties the second receive queue.
 */
#define ZT_FW_REPLY	0x610f7f00	/* unused padding too */
#define ZT_FW_REPLY_CALL 0x610d3d28

static const u8 zt_fw_reply[] = {
	0x41, 0x11, 0x06, 0xc6, 0xef, 0x60, 0x9f, 0xb5, 0xef, 0xf0, 0x1d, 0xe7,
	0xef, 0x60, 0x1f, 0xb3, 0xb2, 0x40, 0x41, 0x01, 0x82, 0x80,
};

static const u8 zt_fw_reply_call[] = { 0xef, 0x40, 0x82, 0x1d };

/* A corrected copy of the image, NULL if it is not the known version */
static u8 *zt_fw_fixed(struct zt_dev *z, const struct firmware *fw)
{
	u8 *d, *sec;
	int i;

	if (!fw_fix)
		return NULL;
	if ((crc32_le(~0, fw->data, fw->size) ^ ~0) != ZT_FW_CRC) {
		dev_info(&z->intf->dev, "unknown firmware version, loading it unchanged\n");
		return NULL;
	}
	d = kvmalloc(fw->size, GFP_KERNEL);
	if (!d)
		return NULL;
	memcpy(d, fw->data, fw->size);
	/* one section, its file offset in the first table entry */
	sec = d + get_unaligned_le32(d + 9 + 15);
	zt_fw_put(sec, ZT_FW_HOOK, zt_fw_hook, sizeof(zt_fw_hook));
	zt_fw_put(sec, ZT_FW_FIX, zt_fw_fix, sizeof(zt_fw_fix));
	zt_fw_put(sec, ZT_FW_MEDIAN, zt_fw_median, sizeof(zt_fw_median));
	for (i = 0; i < ARRAY_SIZE(zt_fw_rc); i++)
		zt_fw_put(sec, zt_fw_rc[i].addr, zt_fw_rc[i].jal, sizeof(zt_fw_rc[i].jal));
	zt_fw_put(sec, ZT_FW_REPLY, zt_fw_reply, sizeof(zt_fw_reply));
	zt_fw_put(sec, ZT_FW_REPLY_CALL, zt_fw_reply_call, sizeof(zt_fw_reply_call));
	z->fw_fixed = true;
	return d;
}

static int zt_boot(struct zt_dev *z)
{
	const struct firmware *fw, *st = NULL;
	const u8 *img;
	u8 *fixed = NULL;
	u8 run[2 + 6 * 11];
	u32 run_len = 0;
	int ret, count, i;

	ret = request_firmware(&fw, "zt9612_fw.bin", &z->intf->dev);
	if (ret) {
		dev_err(&z->intf->dev, "request_firmware failed: %d\n", ret);
		return ret;
	}
	if (fw->size < 9 || get_unaligned_le16(fw->data) != ZT_MAGIC) {
		ret = -EINVAL;
		goto out;
	}
	count = fw->data[8];
	dev_dbg(&z->intf->dev, "firmware: pid=%#06x sections=%u size=%zu\n",
		get_unaligned_le32(fw->data + 4), count, fw->size);
	if (count > 6 || fw->size < 9 + count * 19) {
		ret = -EINVAL;
		goto out;
	}

	fixed = zt_fw_fixed(z, fw);
	img = fixed ? fixed : fw->data;

	z->pl[0] = SUB_FW_START;
	for (i = 0; i < 3; i++) {
		ret = zt_send(z, T_FW_START, z->pl, 1);
		if (ret)
			goto out;
		if (!zt_wait_fw_ack(z, SUB_FW_READY, 3000)) {
			dev_dbg(&z->intf->dev, "hello ack: yes (try %d)\n", i + 1);
			break;
		}
		dev_warn(&z->intf->dev, "hello ack timeout (try %d/3)\n", i + 1);
	}
	if (i == 3) {
		dev_err(&z->intf->dev, "device silent - wrong state? (needs fresh CD->wifi switch)\n");
		ret = -ETIMEDOUT;
		goto out;
	}

	for (i = 0; i < count; i++) {
		const u8 *e = fw->data + 9 + i * 19;
		u32 addr = get_unaligned_le32(e + 7);
		u32 len = get_unaligned_le32(e + 11);
		u32 foff = get_unaligned_le32(e + 15);

		if ((u64)foff + len > fw->size) {
			ret = -EINVAL;
			goto out;
		}
		ret = zt_write_blocks(z, addr, img + foff, len);
		if (ret)
			goto out;
		put_unaligned_le32(addr, run + 2 + run_len * 11 + 0);
		put_unaligned_le32(len, run + 2 + run_len * 11 + 4);
		put_unaligned_le16(get_unaligned_le16(e + 1), run + 2 + run_len * 11 + 8);
		run[2 + run_len * 11 + 10] = e[0];
		run_len++;
	}

	ret = request_firmware(&st, "zt9612_settings.bin", &z->intf->dev);
	if (!ret) {
		ret = zt_write_blocks(z, SETTINGS_ADDR, st->data, st->size);
		release_firmware(st);
		if (ret)
			goto out;
	} else {
		dev_warn(&z->intf->dev, "no settings firmware, skipping\n");
		ret = 0;
	}

	run[0] = SUB_RUN;
	run[1] = (u8)run_len;
	dev_dbg(&z->intf->dev, "RUN (%u sections)\n", run_len);
	ret = zt_send(z, T_FW_WRITE, run, 2 + run_len * 11);
	if (ret)
		goto out;

	/*
	 * RUN indication (type 0x0100, id 0x0200) comes once the firmware starts
	 * its IPC; an MM_RESET sent before it gets no CFM.
	 */
	{
		unsigned long end = jiffies + msecs_to_jiffies(3000);
		u16 type = 0;
		int len = 0;

		while (time_before(jiffies, end)) {
			if (zt_recv(z, &type, &len, 100))
				continue;
			dev_dbg(&z->intf->dev, "boot notify: type=%#06x len=%d\n", type, len);
			break;
		}
		msleep(50);
	}
out:
	kvfree(fixed);
	release_firmware(fw);
	return ret;
}

/* ------------------------------------------------------------------ TX data path */

static int zt_send_filter(struct zt_dev *z)	/* call with z->lock held */
{
	u8 p[4];

	z->rx_filter = zt_rx_filter(z->fif_last) | ZT_RX_FILTER_OR(z);
	put_unaligned_le32(z->rx_filter, p);
	return zt_cmd_fifo(z, 0x000e, p, 4, 0x000f, 1000);
}

/*
 * Append one 802.11 frame to a TX transfer buffer: WLAN header + 28-byte
 * descriptor + frame, padded to 8 bytes. The WLAN hlen is 28 + frame length
 * (a 111-byte probe request has hlen 139); without the WLAN header the
 * firmware asserts and the device falls back to ROM mode.
 *
 * at is the write offset inside the transfer (0 = first unit, > 0 = an
 * aggregate). No USB I/O here; callers decide when to send.
 *
 * Returns the total length including padding, or a negative errno.
 */

/* ================================================================== vendor TX descriptor
 * Metadata the vendor's FUN_140008ec8 gathers into sw_txhdr, carried from .tx to the
 * builder in info->control.rates (unused: HAS_RATE_CONTROL, the firmware does RC).
 */
struct zt_txmeta {
	u8 valid;
	/* desc +0x08, +0x09, +0x0a low nibble; qn[7:4] beacon queue override */
	u8 vif, sta, qn;
	u8 fl;			/* sw+0x1f: b0 hw_key, b1 AMPDU, b3 NO_ACK, b6 no-CCK 2.4 */
	u8 icv, hid, tid;
	u32 w18;		/* desc +0x18: 0x003f0000 or PAID/GID << 16 */
};

#define ZT_TXM(skb) ((struct zt_txmeta *)IEEE80211_SKB_CB(skb)->control.rates)
#define ZT_TXM_MAGIC	0xa5	/* control.rates overlaps it: only this value means "ours" */
#define ZT_TXM_OK(skb)	(ZT_TXM(skb)->valid == ZT_TXM_MAGIC)
#define ZT_TXF_HWKEY	BIT(0)
#define ZT_TXF_AMPDU	BIT(1)
#define ZT_TXF_PEER	BIT(2)	/* injected, unicast: see zt_inj_prepare() */
#define ZT_TXF_NOACK	BIT(3)
#define ZT_TXF_RATE	BIT(7)	/* injected: w18[15:0] = rate_config, see zt_inj_prepare() */
#define ZT_TXF_NOCCK	BIT(6)

/*
 * From the firmware itself (descrambled zt9612_fw.bin, re-firmware.md, re-fw-*.md):
 *  - it has no TBTT indication: it beacons on its own TBTT interrupt from a
 *    template, installed from a beacon-queue (4) frame (txl_cntrl_push
 *    0x610d1d80) once the AP vif is active, and only while SCAN_STATE (0x0104)
 *    is 0 and the MM task is not idle. fw_bcn=1 (default) uses that; the host
 *    re-pushes the template when mac80211 changes it and sends TIM via 0x0042.
 *    fw_bcn=0 keeps the old host timer that sends beacons as mgmt frames (q 5).
 *  - frames with a host id (desc +0x06) come back in 0x0211 {n; {id, acked}}
 *    (A-MPDU members excepted); ack_rep=1 (default) asks for that, frames
 *    without an id are reported at USB completion (vendor FUN_14000a070).
 */
static int fw_bcn = 1;
module_param(fw_bcn, int, 0644);
MODULE_PARM_DESC(fw_bcn, "1 = firmware transmits beacons from the template (default); 0 = host timer sends them as mgmt frames");
static int ack_rep = 1;
module_param(ack_rep, int, 0644);
MODULE_PARM_DESC(ack_rep, "request firmware ACK reports (0x0211) for non-aggregated unicast frames (default 1)");
static int survey = 1;
module_param(survey, int, 0644);
MODULE_PARM_DESC(survey, "channel survey from the fw 0x020c reports (iw survey dump, hostapd ACS)");
static int hw_gcmp = 1;
module_param(hw_gcmp, int, 0644);
MODULE_PARM_DESC(hw_gcmp, "hand GCMP-128/256 and CCMP-256 keys to the firmware (codes 6/7/8; default 1)");

/* FUN_140008cf0: frame class from the LLC/SNAP payload of a data frame */
static u8 zt_v_class(const u8 *f, u16 flen, bool sw_iv_present)
{
	u16 fc = get_unaligned_le16(f), et;
	int h = ieee80211_hdrlen(cpu_to_le16(fc));
	const u8 *l3;
	int n;

	if ((fc & 0x0c) != 0x08 || (fc & 0x40) /* null / QoS-null: built by mac80211 */)
		return 0;
	if ((fc & 0x4000) && sw_iv_present)
		h += 8;			/* CCMP header left by mac80211 (GENERATE_IV) */
	if (flen < h + 8 || memcmp(f + h, "\xaa\xaa\x03\x00\x00\x00", 6))
		return 0x17;
	et = get_unaligned_be16(f + h + 6);
	l3 = f + h + 8;
	n = flen - h - 8;
	if (et == ETH_P_ARP)
		return 5;
	if (et == ETH_P_PAE) {
		u16 ki;
		bool ack, mic, data, pair;

		if (n < 99 || l3[1] != 3)
			return 0x17;
		ki = get_unaligned_be16(l3 + 5);
		ack = ki & BIT(7);
		mic = ki & BIT(8);
		pair = ki & BIT(3);
		data = get_unaligned_be16(l3 + 97) != 0;
		if (pair) {
			if (ack && !mic)
				return 6;
			if (!ack && mic && data)
				return 7;
			if (ack && mic && data)
				return 8;
			if (!ack && mic && !data)
				return 9;
		} else {
			if (ack && mic && data)
				return 10;
			if (!ack && mic && !data)
				return 11;
		}
		return 0x17;
	}
	if (et == ETH_P_IP && n >= 20 && (l3[0] >> 4) == 4) {
		int ihl = (l3[0] & 0xf) * 4, tot = get_unaligned_be16(l3 + 2);
		const u8 *l4 = l3 + ihl;
		int m = n - ihl;

		if (m < 8)
			return 0x17;
		if (l3[9] == IPPROTO_UDP) {
			u16 sp = get_unaligned_be16(l4), dp = get_unaligned_be16(l4 + 2);

			if ((sp == 67 || sp == 68 || dp == 67 || dp == 68) && m > 8 + 240) {
				const u8 *o = l4 + 8 + 240, *e = l4 + m;	/* FUN_140008a64 */

				while (o + 2 <= e && o[0] != 255) {
					if (o[0] == 0) {
						o++;
						continue;
					}
					if (o[0] == 53 && o[1] >= 1 && o + 3 <= e)
						return o[2] >= 1 && o[2] <= 4 ? o[2] : 0x12;
					o += 2 + o[1];
				}
			}
			return 0x12;
		}
		if (l3[9] == IPPROTO_TCP && m >= 20) {
			int thl = (l4[12] >> 4) * 4;

			return tot - ihl - thl > 0 ? 0x13 : 0x14;
		}
		if (l3[9] == IPPROTO_ICMP) {
			if (l4[0] == 8)
				return 0x15;
			if (l4[0] == 0)
				return 0x16;
		}
	}
	return 0x17;
}

/* FUN_14002c610: the 28-byte descriptor after the WLAN header */
static void zt_v_fill_desc(u8 *d, const struct zt_txmeta *m, const u8 *f, u16 flen)
{
	u16 fc = get_unaligned_le16(f);
	u8 cls = zt_v_class(f, flen, m->fl & ZT_TXF_HWKEY);
	u8 q = m->qn & 0xf;
	bool vip = (fc & 0x0c) == 0x08 && cls >= 1 && cls <= 11;

	memset(d, 0, TX_DESC_LEN);
	put_unaligned_le32(0xffffffff, d + 0);
	put_unaligned_le16(flen + m->icv, d + 4);
	d[6] = m->hid & 0x1f;				/* pad << 5 = 0 on ztop */
	d[7] = m->tid;
	d[8] = m->vif;
	d[9] = m->sta;
	if ((fc & 0xfc) == 0x80)
		q = (m->qn >> 4) ? (m->qn >> 4) : 4;	/* beacon: 4 (vendor) */
	else if ((fc & 0x0c) == 0)
		q = 5;					/* other mgmt */
	d[10] = q | ((m->fl & ZT_TXF_HWKEY) ? 0x10 : 0) | (vip ? 0x20 : 0) |
		((m->fl & ZT_TXF_NOCCK) ? 0x40 : 0);
	d[11] = cls & 0x1f;
	put_unaligned_le16((m->fl & ZT_TXF_AMPDU) ? 0x40 : 0, d + 12);
	put_unaligned_le16(flen >= 24 ? (get_unaligned_le16(f + 22) >> 4) & 0xfff : 0, d + 14);
	/* the answer to wait for: none or an ACK, bits 10:9 of the MAC's control word */
	put_unaligned_le32((m->fl & ZT_TXF_NOACK) ? 0 : 0x200, d + 20);
	put_unaligned_le32(m->w18, d + 24);
#ifdef ZT9612_DEBUG
	{
		static int shown;

		static int shown_hid;

		if (m->hid && shown_hid < 6) {
			shown_hid++;
			pr_debug("zt9612 hid desc fc %04x hid %u:\n", fc, m->hid);
			print_hex_dump(KERN_INFO, "zt9612 hid desc: ", DUMP_PREFIX_OFFSET,
				       16, 1, d, TX_DESC_LEN, false);
		}
		if ((fc & 0xfc) == 0x80 && shown < 2) {
			shown++;
			print_hex_dump(KERN_INFO, "zt9612 bcn desc: ", DUMP_PREFIX_OFFSET,
				       16, 1, d, TX_DESC_LEN, false);
		}
	}
#endif
}

static int zt_tx_build(struct zt_dev *z, u8 *buf, size_t buf_size, size_t at,
		       const u8 *frame, u16 flen)
{
	size_t total = at;
	u8 *d;

	if (!buf || flen < 10)
		return -EINVAL;

	{
		bool is_data = (frame[0] & 0x0c) == 0x08;	/* 802.11 type == data */
		bool protected = (flen >= 2) && (frame[1] & 0x40);
		bool mcast = (flen >= 5) && (frame[4] & 0x01);

		if (total + 8 + TX_DESC_LEN + flen > buf_size)
			return -ENOSPC;
		d = buf + total + 8;
		memset(d, 0, TX_DESC_LEN);
		put_unaligned_le32(0xffffffff, d + 0);
		put_unaligned_le16(flen, d + 4);
		put_unaligned_le16(0x0700, d + 6);
		if (z->sta_valid && is_data && protected && !mcast)
			put_unaligned_le16((u16)(z->sta_idx << 8), d + 8);
		else
			put_unaligned_le16(0xff00, d + 8);
		{
			u16 fseq = (flen >= 24) ?
				(u16)(((frame[22] | (frame[23] << 8)) >> 4) & 0xfff) : 0;

			put_unaligned_le16(fseq, d + 14);
		}
		put_unaligned_le16(0x003f, d + 26);
		if (z->tx_meta)
			zt_v_fill_desc(d, z->tx_meta, frame, flen);
		memcpy(d + TX_DESC_LEN, frame, flen);

		memcpy(buf + total, "WLAN", 4);
		/* vendor hlen = desc + MPDU incl. ICV; only the MPDU bytes are sent */
		put_unaligned_le16(TX_DESC_LEN + flen +
				   (z->tx_meta ? z->tx_meta->icv : 0),
				   buf + total + 4);
		put_unaligned_le16(TX_TYPE_DATA, buf + total + 6);
		total += 8 + TX_DESC_LEN + flen;
	}
	while (total & 7) {
		if (total >= buf_size)
			return -ENOSPC;
		buf[total++] = 0;
	}
	return (int)total;
}

/*
 * Synchronous single-frame path: one unit per bulk transfer.
 */
static int zt_tx_frame(struct zt_dev *z, const u8 *frame, u16 flen)
{
	u8 *buf = z->txd;
	int total, ret, sent = 0;

	if (!READ_ONCE(z->alive) || !z->ep_tx || !buf)
		return -ENODEV;

	total = zt_tx_build(z, buf, ZT_TX_BUF_SIZE, 0, frame, flen);
	if (total < 0)
		return total;

	ret = usb_bulk_msg(z->udev, usb_sndbulkpipe(z->udev, EP_TX_NUM),
			   buf, total, &sent, 1000);
	if (ret) {
		dev_warn(&z->intf->dev, "tx: bulk OUT failed (%d)\n", ret);
		return ret;
	}
	z->tx_frames++;
	return 0;
}

/* count one device-to-host IPC message id (debugfs ipc_hist) */
static void zt_note_msg(struct zt_dev *z, const u8 *frame, int len)
{
	u16 id;

	if (len < 10 || memcmp(frame, "WLAN", 4))
		return;
	if (get_unaligned_le16(frame + 6) != T_IPC)
		return;
	id = get_unaligned_le16(frame + 8);
	z->ipc_hist[((id >> 8) & 7) << 8 | (id & 0xff)]++;	/* fw: task = id >> 8 */
}

/*
 * Hand an RX frame to mac80211. Each RX transfer is WLAN header + per-frame
 * descriptor + 802.11 frame; type 0x0000 has a 48-byte descriptor, 0x0004 a
 * 52-byte one. Runs in URB completion context (GFP_ATOMIC,
 * ieee80211_rx_irqsafe()).
 */
static void zt_rx_inject(struct zt_dev *z, const u8 *buf, int len)
{
	struct ieee80211_rx_status *st;
	struct ieee80211_channel *chan;
	struct sk_buff *skb;
	const u8 *d, *payload;
	u16 hlen, type, freq;
	s8 rssi;
	int off, flen;

	if (len < 8)
		return;
	hlen = get_unaligned_le16(buf + 4);
	type = get_unaligned_le16(buf + 6);

	/*
	 * The 52-byte type-0x0004 descriptor is a 4-byte prefix followed by the
	 * 48-byte type-0x0000 layout, so drop the prefix and read both with the
	 * same offsets. Always decide by type.
	 */
	switch (type) {
	case T_RX_DATA0:
		off = 48;
		d = buf + 8;
		break;
	case T_RX_DATA4:
		off = 52;
		d = buf + 12;		/* payload + 4 */
		break;
	default:
		return;			/* IPC / event frames are not for mac80211 */
	}
	if (hlen <= off || 8 + hlen > len)
		return;
	flen = hlen - off;
	/* fw strips the FCS: ACK/CTS arrive as 10 bytes, RTS 16, BAR 20 (re-fw-rx.md) */
	if (flen < 10 || flen > 0x2000 ||
	    (flen < 24 && (get_unaligned_le16(buf + 8 + off) & 0x000c) != 0x0004))
		return;
	payload = buf + 8 + off;

	skb = __dev_alloc_skb(flen + 32, GFP_ATOMIC);
	if (!skb)
		return;
	skb_put_data(skb, payload, flen);

	/* count beacons (0x80) and probe responses (0x50) */
	if (flen >= 24) {
		u16 fc = get_unaligned_le16(payload);

		if ((fc & 0x00fc) == 0x0080)
			z->rx_beacons++;
		else if ((fc & 0x00fc) == 0x0050)
			z->rx_probe_resp++;
	}

	st = IEEE80211_SKB_RXCB(skb);
	memset(st, 0, sizeof(*st));

	/*
	 * Vendor RX status (FUN_14000b460), statinfo = u32 at descriptor +0x24, HE
	 * mpdu_status: decr_type = bits 5:2, decr_err bit 6, undef_err bit 7, fcs_err bit 8,
	 * frm_successful_rx bit 13. Measured: CCMP frames arrive decrypted,
	 * CCMP header still in place, MIC gone (decr_type 3, statinfo 0x8a08780d).
	 *   0: unencrypted; dropped if the protected bit is set
	 *   1,2 (WEP/TKIP): DECRYPTED | ICV_STRIPPED
	 *   3..7 (CCMP/GCMP/WAPI): DECRYPTED | MIC_STRIPPED
	 *   15 (no key): passed up untouched;   8..14: dropped
	 * When frm_successful_rx is clear: fcs_err drops (FAILED_FCS_CRC); decr_err drops
	 * unless decr_type is 15 or it is a protected Auth (shared key).
	 * The vendor strips no bytes; mac80211 removes the IV (GENERATE_IV keys).
	 */
	{
		u32 si = get_unaligned_le32(d + 0x24);
		u8 dt = (si >> 2) & 0xf;
		u16 fc1 = get_unaligned_le16(payload);

		if (!(si & BIT(13))) {
			if (si & BIT(8)) {
				z->rx_v_drop[0]++;
				goto v_drop;
			}
			if ((si & BIT(6)) && dt != 15 &&
			    !((fc1 & 0xfc) == 0xb0 && (fc1 & 0x4000))) {
				z->rx_v_drop[1]++;
				goto v_drop;
			}
		}
		switch (dt) {
		case 0:
			/*
			 * Protected management frame the hardware left encrypted:
			 * mac80211 decrypts it in software with the same key.
			 */
			if ((fc1 & 0x400c) == 0x4000)
				break;
			if (fc1 & 0x4000) {
				z->rx_v_drop[2]++;
				goto v_drop;
			}
			break;
		case 1: case 2:
			st->flag |= RX_FLAG_DECRYPTED | RX_FLAG_ICV_STRIPPED;
			break;
		case 3: case 4: case 5: case 6: case 7:
			st->flag |= RX_FLAG_DECRYPTED | RX_FLAG_MIC_STRIPPED;
			break;
		case 15:
			break;
		default:
			z->rx_v_drop[3]++;
			goto v_drop;
		}
		goto v_done;
v_drop:
		dev_kfree_skb_any(skb);
		return;
	}
v_done:

	/*
	 * d is the normalised 48-byte descriptor:
	 *   +0x0E  s8 RSSI (dBm)
	 *   +0x28  band (0 = 2.4 GHz, 1 = 5 GHz)
	 *   +0x2A  u16 centre frequency in MHz (the real RX channel; lags a
	 *          channel switch by up to ~22 ms)
	 */
#ifdef ZT9612_DEBUG
	if (READ_ONCE(z->desc_dump)) {
		z->desc_dump--;
		dev_dbg(&z->intf->dev, "rxd t%u fc %04x len %d sa %pM a1 %pM\n", type,
			get_unaligned_le16(payload), flen, payload + 10, payload + 4);
		print_hex_dump(KERN_INFO, "rxd ", DUMP_PREFIX_OFFSET, 16, 1, d, 48, false);
	}
#endif
	/*
	 * rwnx rx_vector_1 at +0x0C, decoded as the vendor does
	 * (usbwifi_ndis650.sys FUN_14000b730): v[0] format(3:0) bw(6:4) pre(7),
	 * v[1] antenna set, v[2] rssi_leg, v[3..4] leg_length/leg_rate, v[5] rssi1,
	 * v[6..7] HT flags/MCS, v[9] VHT MCS/NSS, v[12] HE MCS/NSS.
	 */
	{
		static const s8 legrates_lut[16] = {
			0, 1, 2, 3, -1, -1, -1, -1, 10, 8, 6, 4, 11, 9, 7, 5 };
		const u8 *v = d + 0x0c;
		u8 fmt = v[0] & 0xf, bw = (v[0] >> 4) & 7;
		int c;

		switch (fmt) {
		case 0: case 1:	/* NON-HT, NON-HT-DUP-OFDM */
			st->encoding = RX_ENC_LEGACY;
			st->rate_idx = max_t(int, legrates_lut[v[4] >> 4], 0);
			if (!(v[0] & 0x80))
				st->enc_flags |= RX_ENC_FLAG_SHORTPRE;
			break;
		case 2: case 3:	/* HT-MF, HT-GF */
			st->encoding = RX_ENC_HT;
			st->rate_idx = v[7] & 0x7f;
			if (fmt == 3)
				st->enc_flags |= RX_ENC_FLAG_HT_GF;
			if (v[6] & 0x04)
				st->enc_flags |= RX_ENC_FLAG_SHORT_GI;
			if (v[7] & 0x80)
				st->enc_flags |= RX_ENC_FLAG_LDPC;
			break;
		case 4:		/* VHT */
			st->encoding = RX_ENC_VHT;
			st->rate_idx = v[9] & 0xf;
			st->nss = ((v[9] >> 4) & 7) + 1;
			if (v[6] & 0x04)
				st->enc_flags |= RX_ENC_FLAG_SHORT_GI;
			if (v[9] & 0x80)
				st->enc_flags |= RX_ENC_FLAG_LDPC;
			break;
		default:	/* HE SU/MU/ER/TB */
			st->encoding = RX_ENC_HE;
			st->rate_idx = v[12] & 0xf;
			st->nss = ((v[12] >> 4) & 7) + 1;
			if (v[12] & 0x80)
				st->enc_flags |= RX_ENC_FLAG_LDPC;
			break;
		}
		st->bw = bw == 1 ? RATE_INFO_BW_40 : bw == 2 ? RATE_INFO_BW_80 :
			 bw == 3 ? RATE_INFO_BW_160 : RATE_INFO_BW_20;
		/*
		 * rssi1 reaches 0 / +1 dBm from a transmitter a few cm away
		 * (measured, two adapters side by side). mac80211 averages
		 * -signal in an unsigned EWMA, so a positive value wraps it
		 * (station dump "signal avg: 122"). The receiver is saturated
		 * there anyway: report -1 dBm.
		 */
		rssi = min_t(s8, (s8)v[5], -1);
		st->chains = v[1] & 0xf;
		for (c = 0; c < 4; c++)
			if (st->chains & BIT(c))
				st->chain_signal[c] = rssi;
		st->signal = rssi;
	}

	freq = get_unaligned_le16(d + 0x2A);
	chan = freq ? ieee80211_get_channel(z->hw->wiphy, freq) : NULL;
	if (!chan) {
		/* a frequency outside the registered bands: use the current one,
		 * or mac80211 drops the frame for want of a channel
		 */
		chan = READ_ONCE(z->hw->conf.chandef.chan);
		freq = chan ? chan->center_freq : 2412;
		chan = ieee80211_get_channel(z->hw->wiphy, freq);
	}
	st->freq = freq;
	st->band = chan ? chan->band : NL80211_BAND_2GHZ;
	/* vendor: legacy index is into the 12-rate table; 5 GHz bands start at OFDM */
	if (st->encoding == RX_ENC_LEGACY && st->band == NL80211_BAND_5GHZ)
		st->rate_idx = max_t(int, st->rate_idx - 4, 0);
	ieee80211_rx_irqsafe(z->hw, skb);
}

static void zt_rx_complete(struct urb *urb)
{
	struct zt_dev *z = urb->context;
	int len = urb->actual_length;
	u8 *rxb = urb->transfer_buffer;	/* one of rx_urbs buffers */

	/* unloading (alive = 0): do not touch the buffers, only account the URB */
	if (!READ_ONCE(z->alive)) {
		if (atomic_dec_and_test(&z->rx_pending))
			complete(&z->rx_done);
		return;
	}
	if (urb->status) {
		z->rx_urb_err++;
		z->rx_last_status = urb->status;
	}
	if (urb->status == 0 && len >= 8 && !memcmp(rxb, "WLAN", 4)) {
		u16 flen = (u16)len;
		u16 ftype = get_unaligned_le16(rxb + 6);

		{	/* diag: bytes past the first unit (hlen + 8)? */
			u16 h0 = get_unaligned_le16(rxb + 4);

			if (len > h0 + 8 + 4)
				z->rx_multi++;
		}

		/* RX frame type statistics */
		if (ftype == 0x0000) {
			z->rx_type_cnt[0]++;
		} else if (ftype == 0x0004) {
			z->rx_type_cnt[1]++;
		} else if (ftype == 0x0100) {
			z->rx_type_cnt[2]++;
		} else if (ftype == 0x0300) {
			z->rx_type_cnt[3]++;
		} else {
			z->rx_type_cnt[4]++;
			z->last_other_type = ftype;
		}
		if (ftype == 0x0100)
			zt_note_msg(z, rxb, len);

		/* firmware indications the vendor dispatches itself (table 0x1400eb440) */
		if (ftype == 0x0100 && len >= 16) {
			u16 mid = get_unaligned_le16(rxb + 8);

			/*
			 * This firmware's own ids (fw handler table, re-fw-msgs.md), not the
			 * upstream rwnx names the Windows tables carry: it has no TBTT
			 * indication (it beacons itself), 0x0201 is connection loss (beacon
			 * timer 0x610d9608: >100 missed beacons, or a failed PS null frame),
			 * 0x0211 the ACK report (txl_cfm 0x610d1452), 0x0601 the 1 s
			 * per-station statistics with the current TX rate (0x610ec7ec).
			 */
			if (mid == 0x0201) {		/* connection loss, params { u8 vif } */
				struct zt_v_bl bl = { .idx = rxb[16] };

				z->bcnloss_cnt++;
				ieee80211_iterate_active_interfaces_atomic(z->hw,
					IEEE80211_IFACE_ITER_NORMAL, zt_v_bcn_loss_iter, &bl);
				goto resubmit;
			}
			if (mid == 0x0203 && len >= 19) {
				struct zt_v_cqm c = {
					.idx = rxb[16], .below = rxb[17], .rssi = (s8)rxb[18],
				};

				ieee80211_iterate_active_interfaces_atomic(z->hw,
					IEEE80211_IFACE_ITER_NORMAL, zt_v_cqm_iter, &c);
				goto resubmit;
			}
			if (mid == 0x0202 && len >= 18) {	/* beacon sent, { vif, CSA count } */
				struct zt_v_bl c = { .idx = rxb[16] };

				if (READ_ONCE(z->bcn_vif) && rxb[16] == READ_ONCE(z->fw_bcn_vif)) {
					WRITE_ONCE(z->tick_when, jiffies);
					WRITE_ONCE(z->tick_left, rxb[17]);
					queue_work(system_highpri_wq, &z->tick_work);
				}
				if (rxb[17] <= 1)
					ieee80211_iterate_active_interfaces_atomic(z->hw,
						IEEE80211_IFACE_ITER_NORMAL, zt_v_csa_iter, &c);
				goto resubmit;
			}
			if (mid == 0x020c) {
				zt_v_survey(z, rxb + 16, len - 16);
				goto resubmit;
			}
			if (mid == 0x0601) {
				zt_v_rrm_stat(z, rxb + 16, len - 16);
				goto resubmit;
			}
			if (mid == 0x0211) {		/* ACK report {n; n x {host id, acked}} */
				zt_v_ack_report(z, rxb + 16, len - 16);
				goto resubmit;
			}
		}
		/* only IPC goes to the command waiters; data frames there just fill it */
		if (ftype == 0x0100 && kfifo_avail(&z->rx_fifo) >= flen + 2) {
			kfifo_in(&z->rx_fifo, (u8 *)&flen, 2);
			kfifo_in(&z->rx_fifo, rxb, flen);
			wake_up_interruptible(&z->rx_wait);
		}
		/*
		 * Every RX frame goes to mac80211 (auth / assoc / data too), but only
		 * while the hw is started: with local->started = 0 mac80211 warns
		 * for each injected frame.
		 */
		if (READ_ONCE(z->hw) && READ_ONCE(z->mac_started))
			zt_rx_inject(z, rxb, len);
	}
resubmit:
	if (READ_ONCE(z->rx_running)) {
		int err = usb_submit_urb(urb, GFP_ATOMIC);

		if (!err)
			return;
		/* one read fewer in flight; below 4 the firmware stops receiving */
		z->rx_resub_fail++;
		dev_warn_ratelimited(&z->intf->dev, "rx resubmit failed: %d (%d in flight)\n",
				     err, atomic_read(&z->rx_pending) - 1);
	}
	/*
	 * Wake the waiter when RX is being stopped too, not only on
	 * disconnect, or zt_rx_stop() waits its full 2 s on idle URBs.
	 */
	if (atomic_dec_and_test(&z->rx_pending))
		complete(&z->rx_done);
}

/*
 * RX: the vendor keeps a pool of RX_URB_POOL_CNT = 0x180 read requests
 * (FUN_1400750d0, usb_adapter.c); one MPDU per transfer on this chip. We keep
 * rx_urbs reads in flight (one was a hard ~4.5k frames/s ceiling, 12-23).
 */
static int zt_rx_start(struct zt_dev *z)
{
	int i, n = clamp(rx_urbs, 8, ZT_RX_URBS);

	z->rx_n = 0;
	init_completion(&z->rx_done);
	atomic_set(&z->rx_pending, 0);
	z->rx_running = true;
	for (i = 0; i < n; i++) {
		struct urb *u = usb_alloc_urb(0, GFP_KERNEL);
		u8 *b = kmalloc(ZT_RX_BUF_SIZE, GFP_KERNEL);

		if (!u || !b) {
			usb_free_urb(u);
			kfree(b);
			break;
		}
		usb_fill_bulk_urb(u, z->udev, usb_rcvbulkpipe(z->udev, z->ep_in),
				  b, ZT_RX_BUF_SIZE, zt_rx_complete, z);
		z->rx_urbs[z->rx_n++] = u;
		atomic_inc(&z->rx_pending);
		if (usb_submit_urb(u, GFP_KERNEL)) {
			atomic_dec(&z->rx_pending);	/* no completion will come */
			break;
		}
	}
	if (!atomic_read(&z->rx_pending)) {
		z->rx_running = false;
		return -EIO;
	}
	return 0;
}

/*
 * Never wait unbounded when stopping RX: on a hung device usb_kill_urb()
 * blocks forever on an in-flight URB and takes unload / unplug (and the
 * xhci thread) with it. Poison (no resubmit + async unlink), then wait up to
 * 2 s; on timeout leak the instance rather than risk a use-after-free.
 * Returns 0 if the URBs can be freed, -ETIMEDOUT if they were leaked (the
 * caller must not free them).
 */
static int zt_rx_stop(struct zt_dev *z)
{
	int ret = 0;

	int i;

	if (!z->rx_n)
		goto out;
	if (READ_ONCE(z->rx_running)) {
		WRITE_ONCE(z->rx_running, false);
		for (i = 0; i < z->rx_n; i++)
			usb_unlink_urb(z->rx_urbs[i]);
		if (atomic_read(&z->rx_pending) &&
		    !wait_for_completion_timeout(&z->rx_done, msecs_to_jiffies(2000))) {
			dev_warn(&z->intf->dev,
				 "rx urbs not reaped in 2 s (device hung?), leaking them to avoid a use-after-free\n");
			ret = -ETIMEDOUT;
			goto out;
		}
	}
	for (i = 0; i < z->rx_n; i++) {
		kfree(z->rx_urbs[i]->transfer_buffer);
		usb_free_urb(z->rx_urbs[i]);
		z->rx_urbs[i] = NULL;
	}
	z->rx_n = 0;
out:
	return ret;
}

#ifdef ZT9612_DEBUG
/*
 * Debug interfaces (make DEBUG=1). They hand raw bytes to the firmware or
 * change what it accepts, and a malformed message is a fatal firmware assert
 * (the device drops back to its CD-ROM identity), so they are not built by
 * default:
 *   /dev/zt9612-N     read: IPC frames from the RX fifo; write / ioctl
 *                     ZT_IOC_TXRAW: a raw "WLAN" frame to EP8 / EP5
 *   debugfs tx_raw    a raw "WLAN" frame to EP5
 *   debugfs rx_filter_or, desc_dump, bcn_kick, vmsg (see below)
 */
#define ZT_TXRAW_MAX	8192	/* vendor tx_agg_max_len */

/* a complete "WLAN" frame from user space: check it if it carries a message */
static bool zt_frame_forbidden(const u8 *f, size_t len)
{
	return len >= 8 && get_unaligned_le16(f + 6) == T_IPC &&
	       zt_msg_forbidden(f + 8, len - 8);
}

/*
 * /dev/zt9612-N ioctl ZT_IOC_TXRAW: user space passes a complete WLAN frame
 * (8-byte header, no padding), sent as is to the TX endpoint. Unlike
 * debugfs, this also works under lockdown=integrity (Secure Boot).
 */
struct zt_txraw_req {
	__u32 len;
	__u32 pad;
	__u64 data;		/* user buffer */
};

#define ZT_IOC_TXRAW	_IOW('Z', 1, struct zt_txraw_req)

static long zt_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct zt_dev *z = file->private_data;
	struct zt_txraw_req req;
	u8 *buf;
	int ret, sent = 0;

	if (cmd != ZT_IOC_TXRAW)
		return -ENOTTY;
	if (!READ_ONCE(z->alive))
		return -ENODEV;
	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.len < 9 || req.len > ZT_TXRAW_MAX)
		return -EINVAL;
	buf = memdup_user((void __user *)(unsigned long)req.data, req.len);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	if (zt_frame_forbidden(buf, req.len)) {
		kfree(buf);
		return -EPERM;
	}
	ret = usb_bulk_msg(z->udev, usb_sndbulkpipe(z->udev, EP_TX_NUM),
			   buf, (int)req.len, &sent, 1000);
	kfree(buf);
	if (ret) {
		dev_warn(&z->intf->dev, "ioctl tx: bulk OUT failed (%d)\n", ret);
		return ret;
	}
	z->tx_frames++;
	return 0;
}

/*
 * debugfs tx_raw: a complete WLAN frame (8-byte header, no padding), sent as
 * is to the TX endpoint.
 */
static ssize_t zt_dbg_tx_write(struct file *f, const char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct zt_dev *z = f->private_data;
	u8 *buf;
	int ret, sent = 0;

	if (!z || !READ_ONCE(z->alive))
		return -ENODEV;
	if (count < 9 || count > ZT_TXRAW_MAX)
		return -EINVAL;
	buf = memdup_user(ubuf, count);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	if (zt_frame_forbidden(buf, count)) {
		kfree(buf);
		return -EPERM;
	}
	ret = usb_bulk_msg(z->udev, usb_sndbulkpipe(z->udev, EP_TX_NUM),
			   buf, (int)count, &sent, 1000);
	kfree(buf);
	if (ret) {
		dev_warn(&z->intf->dev, "dbg tx: bulk OUT failed (%d)\n", ret);
		return ret;
	}
	z->tx_frames++;
	return count;
}

static const struct file_operations zt_dbg_tx_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = zt_dbg_tx_write,
	.llseek = noop_llseek,
};

static ssize_t zt_dbg_filter_read(struct file *f, char __user *ubuf, size_t count,
				  loff_t *ppos)
{
	struct zt_dev *z = f->private_data;
	char b[64];
	int n = scnprintf(b, sizeof(b), "filter %#010x or %#010x fif %#x\n",
			  z->rx_filter, z->rx_filter_or, z->fif_last);

	return simple_read_from_buffer(ubuf, count, ppos, b, n);
}

static ssize_t zt_dbg_filter_write(struct file *f, const char __user *ubuf, size_t count,
				   loff_t *ppos)
{
	struct zt_dev *z = f->private_data;
	u32 v;
	int ret = kstrtou32_from_user(ubuf, count, 0, &v);

	if (ret)
		return ret;
	mutex_lock(&z->lock);
	z->rx_filter_or = v;
	ret = READ_ONCE(z->alive) ? zt_send_filter(z) : 0;
	mutex_unlock(&z->lock);
	dev_dbg(&z->intf->dev, "rx filter -> %#010x (or %#010x)%s\n", z->rx_filter, v,
		ret ? " no CFM" : "");
	return ret ? ret : count;
}

static const struct file_operations zt_dbg_filter_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = zt_dbg_filter_read,
	.write = zt_dbg_filter_write,
	.llseek = default_llseek,
};

static void zt_v_bcn_work(struct work_struct *w);
/* debug: push one beacon now, as a TBTT indication would */
static ssize_t zt_dbg_bcn_write(struct file *f, const char __user *ub, size_t n, loff_t *pos)
{
	struct zt_dev *z = f->private_data;

	if (READ_ONCE(z->bcn_map))
		schedule_work(&z->bcn_work);
	return n;
}

static const struct file_operations zt_dbg_bcn_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = zt_dbg_bcn_write,
};

/* debug: "IIII HEXBYTES" sends vendor message IIII, waits for IIII+1, logs the CFM */
static ssize_t zt_dbg_vmsg_write(struct file *f, const char __user *ub, size_t n, loff_t *pos)
{
	struct zt_dev *z = f->private_data;
	char in[160], *sp;
	u8 body[64], resp[64];
	unsigned int id;
	u16 rl = 0;
	int len = 0, ret;

	if (n >= sizeof(in))
		return -EINVAL;
	if (copy_from_user(in, ub, n))
		return -EFAULT;
	in[n] = 0;
	if (sscanf(in, "%x", &id) != 1)
		return -EINVAL;
	sp = strchr(in, ' ');
	if (sp) {
		sp = skip_spaces(sp);
		while (len < 64 && isxdigit(sp[0]) && isxdigit(sp[1])) {
			if (hex2bin(body + len, sp, 1))
				return -EINVAL;
			len++;
			sp += 2;
		}
	}
	mutex_lock(&z->lock);
	ret = zt_cmd_fifo_resp(z, id, body, len, (id & 1) ? -1 : (int)id + 1, 1000, resp, sizeof(resp),
			       &rl);
	mutex_unlock(&z->lock);
	dev_dbg(&z->intf->dev, "dbg vmsg %#06x %*phN -> %d cfm %*phN\n", id, len, body, ret,
		min_t(int, rl, 32), resp);
	return n;
}

static const struct file_operations zt_dbg_vmsg_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = zt_dbg_vmsg_write,
};

/* ---------------------------------------------------------------- /dev/zt9612-N */
/*
 * One node per adapter, numbered from an IDA like hidraw or watchdog, with the
 * USB interface as parent so /sys/class/misc/zt9612-N/device names the port.
 * An open file holds a reference: after unplug, its calls return -ENODEV and
 * the instance is freed on the last close.
 */
static DEFINE_IDA(zt_misc_ida);

static int zt_open(struct inode *inode, struct file *file)
{
	struct zt_dev *z = container_of(file->private_data, struct zt_dev, misc);

	/* misc_open() holds misc_mtx, which misc_deregister() also takes */
	kref_get(&z->ref);
	file->private_data = z;
	return 0;
}

static ssize_t zt_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct zt_dev *z = file->private_data;
	u8 hdr[2];
	u8 junk[2];
	u16 flen;
	unsigned int copied = 0;
	unsigned long end;

	if (!READ_ONCE(z->alive))
		return -ENODEV;

	/*
	 * Return only once a complete frame is in the fifo; a bare 2-byte length
	 * header may belong to a frame still arriving in URB pieces.
	 */
	end = jiffies + msecs_to_jiffies(3000);
	for (;;) {
		if (kfifo_out_peek(&z->rx_fifo, hdr, 2) == 2) {
			flen = get_unaligned_le16(hdr);
			if (flen > ZT_RX_MAX_FRAME) {	/* garbage: drop the length header */
				if (kfifo_out(&z->rx_fifo, junk, 2) != 2)
					return -EIO;
				continue;
			}
			if (kfifo_len(&z->rx_fifo) >= (unsigned int)flen + 2)
				break;			/* complete frame */
		}
		if (!READ_ONCE(z->alive))
			return -ENODEV;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (time_after(jiffies, end))
			return -ETIMEDOUT;
		if (wait_event_interruptible_timeout(z->rx_wait,
						     kfifo_len(&z->rx_fifo) >= 2 ||
						     !READ_ONCE(z->alive),
						     msecs_to_jiffies(200)) < 0)
			return -ERESTARTSYS;
	}

	if (count < flen)
		return -EINVAL;	/* header left in place: retry with a larger buffer */
	if (kfifo_out(&z->rx_fifo, hdr, 2) != 2)
		return -EIO;
	if (kfifo_to_user(&z->rx_fifo, buf, flen, &copied))
		return -EFAULT;
	return copied;
}

static __poll_t zt_poll(struct file *file, poll_table *wait)
{
	struct zt_dev *z = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &z->rx_wait, wait);
	if (!READ_ONCE(z->alive))
		return EPOLLHUP | EPOLLERR;
	if (kfifo_len(&z->rx_fifo) >= 2)
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static ssize_t zt_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	struct zt_dev *z = file->private_data;
	u8 *tmp;
	int ret;

	if (count < 8 || count > ZT_TXRAW_MAX)
		return -EINVAL;
	if (!READ_ONCE(z->alive))
		return -ENODEV;
	tmp = kmalloc(count, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	if (copy_from_user(tmp, buf, count)) {
		kfree(tmp);
		return -EFAULT;
	}
	if (memcmp(tmp, "WLAN", 4)) {
		kfree(tmp);
		return -EINVAL;
	}
	if (zt_frame_forbidden(tmp, count)) {
		kfree(tmp);
		return -EPERM;
	}
	mutex_lock(&z->lock);
	ret = usb_bulk_msg(z->udev, usb_sndbulkpipe(z->udev, z->ep_out),
			   tmp, count, NULL, 2000);
	mutex_unlock(&z->lock);
	kfree(tmp);
	return ret ? ret : count;
}

static int zt_release(struct inode *inode, struct file *file)
{
	struct zt_dev *z = file->private_data;

	kref_put(&z->ref, zt_delete);
	return 0;
}

static const struct file_operations zt_fops = {	.owner = THIS_MODULE,
	.open = zt_open,
	.read = zt_read,
	.write = zt_write,
	.unlocked_ioctl = zt_ioctl,
	.poll = zt_poll,
	.release = zt_release,
	.llseek = noop_llseek,
};
#endif /* ZT9612_DEBUG */

static ssize_t zt_dbg_hist_read(struct file *f, char __user *ub, size_t n, loff_t *pos)
{
	struct zt_dev *z = f->private_data;
	char *b = kmalloc(8192, GFP_KERNEL);
	int i, l = 0;
	ssize_t r;

	if (!b)
		return -ENOMEM;
	for (i = 0; i < 2048 && l < 8100; i++)
		if (z->ipc_hist[i])
			l += scnprintf(b + l, 8192 - l, "0x%04x %u\n",
				       i, z->ipc_hist[i]);
	r = simple_read_from_buffer(ub, n, pos, b, l);
	kfree(b);
	return r;
}

static ssize_t zt_dbg_hist_write(struct file *f, const char __user *ub, size_t n, loff_t *pos)
{
	struct zt_dev *z = f->private_data;

	memset(z->ipc_hist, 0, sizeof(z->ipc_hist));
	return n;
}

static const struct file_operations zt_dbg_hist_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.llseek = default_llseek,
	.read = zt_dbg_hist_read,
	.write = zt_dbg_hist_write,
};

/*
 * Per-adapter counters in <debugfs>/ieee80211/phyN/zt9612/. The directory lives
 * under the wiphy's, so ieee80211_unregister_hw() removes it before the instance
 * is freed, and two adapters never share (or delete) each other's files.
 */
static void zt_dbg_init(struct zt_dev *z)
{
	struct dentry *zt_dbg_root;

	if (!z->hw || IS_ERR_OR_NULL(z->hw->wiphy->debugfsdir))
		return;
	zt_dbg_root = debugfs_create_dir("zt9612", z->hw->wiphy->debugfsdir);
	if (IS_ERR(zt_dbg_root))
		return;
	debugfs_create_u32("rx_multi", 0400, zt_dbg_root, &z->rx_multi);
	debugfs_create_atomic_t("rx_pending", 0400, zt_dbg_root, &z->rx_pending);
	debugfs_create_u32("rx_urb_err", 0400, zt_dbg_root, &z->rx_urb_err);
	debugfs_create_u32("rx_resub_fail", 0400, zt_dbg_root, &z->rx_resub_fail);
	debugfs_create_u32("rx_last_status", 0400, zt_dbg_root, (u32 *)&z->rx_last_status);
	debugfs_create_u32("txe_xfers", 0400, zt_dbg_root, &z->txe_xfers);
	debugfs_create_u32("txe_units", 0400, zt_dbg_root, &z->txe_units);
	debugfs_create_u32("txe_multi", 0400, zt_dbg_root, &z->txe_multi);
	debugfs_create_u32("txe_err", 0400, zt_dbg_root, &z->txe_err);
	debugfs_create_u32("bcnloss_cnt", 0400, zt_dbg_root, &z->bcnloss_cnt);
	debugfs_create_u32("rx_v_drop_fcs", 0400, zt_dbg_root, &z->rx_v_drop[0]);
	debugfs_create_u32("rx_v_drop_decr", 0400, zt_dbg_root, &z->rx_v_drop[1]);
	debugfs_create_u32("rx_v_drop_unenc", 0400, zt_dbg_root, &z->rx_v_drop[2]);
	debugfs_create_u32("rx_v_drop_type", 0400, zt_dbg_root, &z->rx_v_drop[3]);
	debugfs_create_ulong("rx_t0000", 0400, zt_dbg_root, &z->rx_type_cnt[0]);
	debugfs_create_ulong("rx_t0004", 0400, zt_dbg_root, &z->rx_type_cnt[1]);
	debugfs_create_ulong("rx_t0100", 0400, zt_dbg_root, &z->rx_type_cnt[2]);
	debugfs_create_ulong("rx_t0300", 0400, zt_dbg_root, &z->rx_type_cnt[3]);
	debugfs_create_ulong("rx_tother", 0400, zt_dbg_root, &z->rx_type_cnt[4]);
	debugfs_create_u16("rx_tlast", 0400, zt_dbg_root, &z->last_other_type);
	debugfs_create_file("ipc_hist", 0600, zt_dbg_root, z, &zt_dbg_hist_fops);
	debugfs_create_u32("ackrep_cnt", 0400, zt_dbg_root, &z->ackrep_cnt);
	debugfs_create_u32("bcn_cnt", 0400, zt_dbg_root, &z->bcn_cnt);
	debugfs_create_u32("rx_revived", 0400, zt_dbg_root, &z->rx_revived);
	debugfs_create_ulong("tx_frames", 0400, zt_dbg_root, &z->tx_frames);
	/* mac80211 wake_tx_queue calls */
	debugfs_create_ulong("txq_wakes", 0400, zt_dbg_root, &z->txq_wakes);
#ifdef ZT9612_DEBUG
	debugfs_create_file("tx_raw", 0200, zt_dbg_root, z, &zt_dbg_tx_fops);
	debugfs_create_file("rx_filter_or", 0600, zt_dbg_root, z, &zt_dbg_filter_fops);
	debugfs_create_u32("desc_dump", 0600, zt_dbg_root, &z->desc_dump);
	debugfs_create_file("bcn_kick", 0200, zt_dbg_root, z, &zt_dbg_bcn_fops);
	debugfs_create_file("vmsg", 0200, zt_dbg_root, z, &zt_dbg_vmsg_fops);
#endif
}

/* ================================================================== mac80211
 *
 * wiphy, bands and the mac80211 interface.
 */
static struct ieee80211_channel zt_ch_2ghz[] = {
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2412, .hw_value = 1,  .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2417, .hw_value = 2,  .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2422, .hw_value = 3,  .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2427, .hw_value = 4,  .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2432, .hw_value = 5,  .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2437, .hw_value = 6,  .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2442, .hw_value = 7,  .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2447, .hw_value = 8,  .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2452, .hw_value = 9,  .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2457, .hw_value = 10, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2462, .hw_value = 11, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2467, .hw_value = 12, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2472, .hw_value = 13, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2484, .hw_value = 14, .max_power = 20 },
};

/* rwnx_ratetable, as the vendor driver's .data 0x1400ecdd0: 12 rates, short
 * preamble on 2/5.5/11, hw_value = rate index; 5 GHz uses the OFDM tail.
 */
static struct ieee80211_rate zt_rates_2ghz[] = {
	{ .bitrate = 10,  .hw_value = 0 },
	{ .bitrate = 20,  .hw_value = 1, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 55,  .hw_value = 2, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 110, .hw_value = 3, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 60,  .hw_value = 4 },
	{ .bitrate = 90,  .hw_value = 5 },
	{ .bitrate = 120, .hw_value = 6 },
	{ .bitrate = 180, .hw_value = 7 },
	{ .bitrate = 240, .hw_value = 8 },
	{ .bitrate = 360, .hw_value = 9 },
	{ .bitrate = 480, .hw_value = 10 },
	{ .bitrate = 540, .hw_value = 11 },
};

static const struct ieee80211_supported_band zt_band_2ghz = {
	.band = NL80211_BAND_2GHZ,
	.channels = zt_ch_2ghz,
	.n_channels = ARRAY_SIZE(zt_ch_2ghz),
	.bitrates = zt_rates_2ghz,
	.n_bitrates = ARRAY_SIZE(zt_rates_2ghz),
};

/*
 * 5 GHz: the 25 standard 20 MHz channels the vendor scans. OFDM rates only,
 * as in the vendor's 5 GHz probe request (Supported Rates 0c 12 18 24 30 48
 * 60 6c). DFS / NO_IR flags come from cfg80211 and the regulatory domain;
 * scanning is passive.
 */
static struct ieee80211_channel zt_ch_5ghz[] = {
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5180, .hw_value = 36,  .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5200, .hw_value = 40,  .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5220, .hw_value = 44,  .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5240, .hw_value = 48,  .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5260, .hw_value = 52,  .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5280, .hw_value = 56,  .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5300, .hw_value = 60,  .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5320, .hw_value = 64,  .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5500, .hw_value = 100, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5520, .hw_value = 104, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5540, .hw_value = 108, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5560, .hw_value = 112, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5580, .hw_value = 116, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5600, .hw_value = 120, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5620, .hw_value = 124, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5640, .hw_value = 128, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5660, .hw_value = 132, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5680, .hw_value = 136, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5700, .hw_value = 140, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5720, .hw_value = 144, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5745, .hw_value = 149, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5765, .hw_value = 153, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5785, .hw_value = 157, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5805, .hw_value = 161, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5825, .hw_value = 165, .max_power = 20 },
};

static struct ieee80211_rate zt_rates_5ghz[] = {
	{ .bitrate = 60,  .hw_value = 4 },
	{ .bitrate = 90,  .hw_value = 5 },
	{ .bitrate = 120, .hw_value = 6 },
	{ .bitrate = 180, .hw_value = 7 },
	{ .bitrate = 240, .hw_value = 8 },
	{ .bitrate = 360, .hw_value = 9 },
	{ .bitrate = 480, .hw_value = 10 },
	{ .bitrate = 540, .hw_value = 11 },
};

static const struct ieee80211_supported_band zt_band_5ghz = {
	.band = NL80211_BAND_5GHZ,
	.channels = zt_ch_5ghz,
	.n_channels = ARRAY_SIZE(zt_ch_5ghz),
	.bitrates = zt_rates_5ghz,
	.n_bitrates = ARRAY_SIZE(zt_rates_5ghz),
};

/*
 * Capabilities as the vendor driver sets them (rwnx_wiphy_init path,
 * usbwifi_ndis650.sys FUN_14001cfc8 -> FUN_14001cba4 HT / FUN_14001cd20 VHT /
 * FUN_14001c8dc HE), from its compiled-in rwnx_mod_params (.data 0x1400eb390:
 * ht/vht/he on, VHT MCS0-9, HE MCS0-11, LDPC, STBC, GF, SGI, SGI80, 20/40, 80,
 * A-MSDU, SU+MU beamformee) and the 350b:9612 device entry (.data 0x1401023f8:
 * tx_nss 2, rx_nss 2, both bands).
 */

#define ZT_TX_NSS 2
#define ZT_RX_NSS 2

static struct ieee80211_sband_iftype_data zt_iftd[2][2] = {
	[0] = { { .types_mask = BIT(NL80211_IFTYPE_STATION) | BIT(NL80211_IFTYPE_P2P_CLIENT) },
		{ .types_mask = BIT(NL80211_IFTYPE_AP) | BIT(NL80211_IFTYPE_P2P_GO) } },
	[1] = { { .types_mask = BIT(NL80211_IFTYPE_STATION) | BIT(NL80211_IFTYPE_P2P_CLIENT) },
		{ .types_mask = BIT(NL80211_IFTYPE_AP) | BIT(NL80211_IFTYPE_P2P_GO) } },
};

/* vendor VHT rx_highest table (.data 0x1400dc5b0): MCS7/8/9 at 20/40/80/160 */
static const u16 zt_vht_rate[12] = { 65, 78, 78, 135, 162, 180, 292, 351, 390, 585, 702, 780 };

static u16 zt_mcs_map(int mcs, int nss)
{
	u16 m = 0;
	int i;

	for (i = 0; i < 8; i++)
		m |= (i < nss ? mcs : IEEE80211_VHT_MCS_NOT_SUPPORTED) << (i * 2);
	return m;
}

static void zt_set_caps(struct ieee80211_supported_band *sb, int band)
{
	struct ieee80211_sta_ht_cap *ht = &sb->ht_cap;
	struct ieee80211_sta_vht_cap *vht = &sb->vht_cap;
	const int vmcs = IEEE80211_VHT_MCS_SUPPORT_0_9;	/* min(mcs_map 2, use_2040+1) */
	int i;

	/* band template (.data 0x1400ee7b0 / 0x1400ee820) */
	memset(ht, 0, sizeof(*ht));
	ht->ht_supported = true;
	ht->ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K;
	ht->ampdu_density = IEEE80211_HT_MPDU_DENSITY_8;
	ht->mcs.rx_mask[0] = 0xff;
	ht->mcs.tx_params = IEEE80211_HT_MCS_TX_DEFINED;

	/* FUN_14001cba4 */
	ht->cap = IEEE80211_HT_CAP_SM_PS |
		  (1 << IEEE80211_HT_CAP_RX_STBC_SHIFT) |	/* stbc_on */
		  IEEE80211_HT_CAP_LDPC_CODING |		/* ldpc_on */
		  IEEE80211_HT_CAP_SUP_WIDTH_20_40 |		/* use_2040 */
		  IEEE80211_HT_CAP_TX_STBC |			/* tx_nss > 1 */
		  IEEE80211_HT_CAP_MAX_AMSDU |			/* amsdu_rx_max */
		  IEEE80211_HT_CAP_SGI_20 | IEEE80211_HT_CAP_SGI_40 |
		  IEEE80211_HT_CAP_GRN_FLD;			/* gf_rx_on */
	ht->mcs.rx_mask[4] = 0x01;				/* MCS32 */
	for (i = 0; i < ZT_RX_NSS; i++)
		ht->mcs.rx_mask[i] = 0xff;
	ht->mcs.rx_highest = cpu_to_le16(150 * ZT_RX_NSS);	/* SGI + 40 MHz */
	/* tx_nss == rx_nss: tx_params left as the template's TX_DEFINED */

	/* FUN_14001cd20, called for both bands */
	memset(vht, 0, sizeof(*vht));
	vht->vht_supported = true;
	vht->cap = IEEE80211_VHT_CAP_MAX_A_MPDU_LENGTH_EXPONENT_MASK |	/* template */
		   IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_7991 |
		   IEEE80211_VHT_CAP_SHORT_GI_80 |		/* sgi80 */
		   IEEE80211_VHT_CAP_RXSTBC_1 |			/* stbc_on */
		   IEEE80211_VHT_CAP_RXLDPC |			/* ldpc_on */
		   IEEE80211_VHT_CAP_SU_BEAMFORMEE_CAPABLE |	/* bfmee: 0x7000 */
		   (3 << IEEE80211_VHT_CAP_BEAMFORMEE_STS_SHIFT) |
		   IEEE80211_VHT_CAP_TXSTBC |			/* tx_nss > 1 */
		   IEEE80211_VHT_CAP_MU_BEAMFORMEE_CAPABLE;	/* murx */
	vht->vht_mcs.rx_mcs_map = cpu_to_le16(zt_mcs_map(vmcs, ZT_RX_NSS));
	vht->vht_mcs.tx_mcs_map = cpu_to_le16(zt_mcs_map(vmcs, ZT_TX_NSS));
	if (band == NL80211_BAND_2GHZ) {
		/* 2.4 GHz: SGI80 cleared, highest from the 40 MHz column */
		vht->cap &= ~IEEE80211_VHT_CAP_SHORT_GI_80;
		vht->vht_mcs.rx_highest = cpu_to_le16(zt_vht_rate[3 + vmcs] * ZT_RX_NSS);
		vht->vht_mcs.tx_highest = cpu_to_le16(zt_vht_rate[3 + vmcs] * ZT_TX_NSS);
	} else {
		vht->vht_mcs.rx_highest = cpu_to_le16(zt_vht_rate[6 + vmcs] * ZT_RX_NSS);
		vht->vht_mcs.tx_highest = cpu_to_le16(zt_vht_rate[6 + vmcs] * ZT_TX_NSS);
	}

	/* FUN_14001c8dc: raw element bytes ORed onto a zero template */
	for (i = 0; i < 2; i++) {
		struct ieee80211_sta_he_cap *he = &zt_iftd[band][i].he_cap;
		u8 *mac = he->he_cap_elem.mac_cap_info, *phy = he->he_cap_elem.phy_cap_info;

		memset(he, 0, sizeof(*he));
		he->has_he = true;
		mac[2] |= 0x02;			/* ALL_ACK */
		phy[0] |= 0x02;			/* use_2040: 40 MHz in 2.4 GHz */
		phy[1] |= 0x20;			/* ldpc_on */
		phy[1] |= 0xc0;
		phy[2] |= 0x27;			/* 0x23, tx_nss > 1: 0x27 */
		phy[3] |= 0x24;			/* tx_nss > 1 */
		phy[2] |= 0x08;			/* stbc_on */
		phy[3] |= 0x40;
		phy[4] |= 0x0d;			/* bfmee */
		phy[5] |= 0xc0;
		phy[6] |= 0x6f;
		phy[7] |= 0x04;
		phy[8] |= 0x82;
		phy[9] |= 0x30;
		he->he_mcs_nss_supp.rx_mcs_80 =
			cpu_to_le16(zt_mcs_map(IEEE80211_HE_MCS_SUPPORT_0_11, ZT_RX_NSS));
		he->he_mcs_nss_supp.tx_mcs_80 =
			cpu_to_le16(zt_mcs_map(IEEE80211_HE_MCS_SUPPORT_0_11, ZT_TX_NSS));
		he->he_mcs_nss_supp.rx_mcs_160 = cpu_to_le16(0xffff);
		he->he_mcs_nss_supp.tx_mcs_160 = cpu_to_le16(0xffff);
		he->he_mcs_nss_supp.rx_mcs_80p80 = cpu_to_le16(0xffff);
		he->he_mcs_nss_supp.tx_mcs_80p80 = cpu_to_le16(0xffff);
		if (band == NL80211_BAND_5GHZ) {
			phy[8] &= ~0x02;
			phy[0] &= ~0x02;
			phy[0] |= 0x04;		/* use_2040 || use_80 */
		}
	}
	_ieee80211_set_sband_iftype_data(sb, zt_iftd[band], 2);
}

/*
 * Each wiphy needs its own channels: cfg80211 keeps the regulatory state in
 * them, and takes the flags it finds at registration as permanent. With a
 * shared table a second (or replugged) adapter kept the world domain's NO_IR
 * on 5 GHz whatever country was set later.
 */
static int zt_band_init(struct zt_dev *z, const struct ieee80211_supported_band *tmpl)
{
	struct ieee80211_supported_band *sb = &z->bands[tmpl->band];

	*sb = *tmpl;
	sb->channels = devm_kmemdup(&z->intf->dev, tmpl->channels,
				    tmpl->n_channels * sizeof(*tmpl->channels), GFP_KERNEL);
	if (!sb->channels)
		return -ENOMEM;
	zt_set_caps(sb, tmpl->band);
	z->hw->wiphy->bands[tmpl->band] = sb;
	return 0;
}

static struct zt_dev *zt_from_hw(struct ieee80211_hw *hw)
{
	return *(struct zt_dev **)hw->priv;
}

static int zt_mac_start(struct ieee80211_hw *hw)
{
	struct zt_dev *z = zt_from_hw(hw);

	/*
	 * RX frames may go up only while the hw is started: ieee80211_rx_list()
	 * warns when !local->in_reconfig && !local->started, and local->started
	 * follows drv_start / drv_stop, while the device keeps sending beacons
	 * when the interface is down.
	 */
	WRITE_ONCE(z->mac_started, true);
	schedule_delayed_work(&z->rx_watch, ZT_RX_WATCH);
	dev_dbg(&z->intf->dev, "mac80211: start\n");
	return 0;
}

static void zt_mac_stop(struct ieee80211_hw *hw, bool suspend)
{
	struct zt_dev *z = zt_from_hw(hw);

	WRITE_ONCE(z->mac_started, false);	/* no RX injection from here on */
	cancel_delayed_work_sync(&z->rx_watch);
	{	/* host-id frames whose ACK report will never come now */
		struct sk_buff *q;
		unsigned long fl;
		int k;

		WRITE_ONCE(z->bcn_map, 0);
		WRITE_ONCE(z->bcn_vif, NULL);
		WRITE_ONCE(z->fw_bcn_vif, 0xff);
		hrtimer_cancel(&z->bcn_timer);
		cancel_work_sync(&z->tick_work);
		cancel_work_sync(&z->bcn_work);
		/*
		 * Let an in-flight TX pass finish first, or it could park a new
		 * host-id frame after the purge below; then drop what .tx queued.
		 */
		cancel_work_sync(&z->tx_work);
		while ((q = skb_dequeue(&z->txq)))
			zt_v_free(z, hw, q);
		spin_lock_irqsave(&z->txq_lock, fl);
		z->txq_acs = 0;
		spin_unlock_irqrestore(&z->txq_lock, fl);
		for (k = 1; k < 32; k++) {
			struct sk_buff *skb;

			spin_lock_irqsave(&z->hid_lock, fl);
			skb = NULL;
			if (z->hid_st[k] == ZT_HID_WAIT) {
				skb = z->hid_skb[k];
				z->hid_skb[k] = NULL;
			} else if (z->hid_skb[k]) {	/* still on USB */
				z->hid_st[k] = ZT_HID_FAILED;
			}
			spin_unlock_irqrestore(&z->hid_lock, fl);
			if (skb)
				ieee80211_free_txskb(hw, skb);
		}
	}

	dev_dbg(&z->intf->dev, "mac80211: stop\n");
}

/* nl80211 iftype -> firmware VIF type, as the vendor ztop add_if
 * (usbwifi_ndis650.sys FUN_14001ed2c): IBSS 1, AP 2, MESH 3, MONITOR 4, else STA 0.
 */
struct zt_vif {
	u8 vif_idx;
	u8 txpower_idx, txpower;	/* MM 0x2c CFM, vendor vif+0x362/0x363 */
	bool txpower_ok;
	struct ieee80211_tx_queue_params txq[4];	/* vendor vif+0xa98 */
};

struct zt_sta {
	bool valid;
	u8 sta_idx, hw_sta_idx, vif_idx;	/* vendor sta+0x168/0x169/0x16a */
	u16 paid_gid;				/* (paid << 6) | gid, sta+0x16c/0x16e */
	unsigned long ba_tried;			/* TIDs none_tx_status has started BA on */
	u16 ba_ssn[IEEE80211_NUM_TIDS];		/* txq+0x56: ssn saved at TX_START */
	unsigned long ack_when;	/* last data frame sent outside an A-MPDU for its ACK report */
	u8 ack_fails;		/* such reports without an ACK in a row */
	bool tim;		/* frames wait for it: its bit in the beacon */
};

static struct zt_vif *zt_vif(struct ieee80211_vif *vif)
{
	return (struct zt_vif *)vif->drv_priv;
}

static struct zt_sta *zt_sta(struct ieee80211_sta *sta)
{
	return (struct zt_sta *)sta->drv_priv;
}

static u8 zt_fw_vif_type(enum nl80211_iftype t)
{
	switch (t) {
	case NL80211_IFTYPE_ADHOC:	return 1;
	case NL80211_IFTYPE_AP:		return 2;
	case NL80211_IFTYPE_MESH_POINT:	return 3;
	case NL80211_IFTYPE_MONITOR:	return 4;
	default:			return 0;
	}
}

static void zt_v_bcn_loss_iter(void *data, u8 *mac, struct ieee80211_vif *vif)
{
	struct zt_v_bl *bl = data;

	if (vif->type == NL80211_IFTYPE_STATION && zt_vif(vif)->vif_idx == bl->idx)
		ieee80211_beacon_loss(vif);
}

/* 0x0202 with count 1: the last beacon on the old channel is out */
static void zt_v_csa_iter(void *data, u8 *mac, struct ieee80211_vif *vif)
{
	struct zt_v_bl *c = data;

	if (vif->type == NL80211_IFTYPE_AP && zt_vif(vif)->vif_idx == c->idx &&
	    vif->bss_conf.csa_active)
		ieee80211_csa_finish(vif, 0);
}

static void zt_v_cqm_iter(void *data, u8 *mac, struct ieee80211_vif *vif)
{
	struct zt_v_cqm *c = data;

	if (vif->type == NL80211_IFTYPE_STATION && zt_vif(vif)->vif_idx == c->idx)
		ieee80211_cqm_rssi_notify(vif, c->below ?
					  NL80211_CQM_RSSI_THRESHOLD_EVENT_LOW :
					  NL80211_CQM_RSSI_THRESHOLD_EVENT_HIGH,
					  c->rssi, GFP_ATOMIC);
}

/* MM 0x106 "changed" bits as the firmware reads them (see zt_v_sta_rc_update) */
#define ZT_RC_BW	BIT(0)
#define ZT_RC_NSS	BIT(3)

static int zt_v_sta_del(struct zt_dev *z, u8 sta_idx);
static void zt_v_txe_flush(struct zt_dev *z);
static int zt_v_msg(struct zt_dev *z, u16 id, const void *b, u16 len, bool wait,
		    u8 *resp, u16 rmax, u16 *rlen);
static int zt_v_sta_rc_update(struct zt_dev *z, u8 vif, u8 sta_idx, u8 changed, u8 bw,
			      u8 nss);

/* rwnx_ops_set_rts_threshold (FUN_140002b50): returns 0, nothing sent */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 17, 0)
static int zt_v_mac_set_rts(struct ieee80211_hw *hw, u32 value)
#else
static int zt_v_mac_set_rts(struct ieee80211_hw *hw, int radio_idx, u32 value)
#endif
{
	return 0;
}

/* ztop_ops_sta_rc_update (FUN_1400014e0): only BW/NSS changes, sta->bandwidth + rx_nss */
/*
 * 0x0601, sent by the firmware every second while a station exists
 * (0x610ec7ec): [0] n, MAC/MIB counters, then at +0x69 n x {u8 sta_idx; u8 0;
 * u16 rate_config; u32 0}, rate_config being what rate control is using now.
 * The Windows driver reads the same layout (as its 0x0423, FUN_140015240).
 */
/*
 * 0x020c, sent by the SET_CHANNEL handler (0x610da2ce -> 0x610db532) while SCAN_STATE
 * is 1, for the channel being left. 11 bytes: u16 prim20 MHz (the fw's copy of the
 * SET_CHANNEL body, 0x610fe714+2), s8 noise dBm (PHY 0x26c0b228, polled up to 10
 * times, 0 = none), u32 ms on the channel (TSF 0x26b00120 delta / 1000), u32 CCA
 * busy ms (0x26b00220 / 1000, then cleared). The first change after SCAN_STATE is
 * set only primes the timer.
 */
static void zt_v_survey(struct zt_dev *z, const u8 *p, int len)
{
	u16 f;
	unsigned long fl;
	int i, slot = -1;

	if (!survey || len < 11)
		return;
	f = get_unaligned_le16(p);
	spin_lock_irqsave(&z->surv_lock, fl);
	for (i = 0; i < ARRAY_SIZE(z->surv); i++) {
		if (z->surv[i].freq == f) {
			slot = i;
			break;
		}
		if (!z->surv[i].freq && slot < 0)
			slot = i;
	}
	if (slot >= 0) {
		z->surv[slot].freq = f;
		if ((s8)p[2])
			z->surv[slot].noise = (s8)p[2];
		z->surv[slot].time += get_unaligned_le32(p + 3);
		z->surv[slot].busy += get_unaligned_le32(p + 7);
	}
	spin_unlock_irqrestore(&z->surv_lock, fl);
}

static int zt_v_mac_get_survey(struct ieee80211_hw *hw, int idx,
			       struct survey_info *survey)
{
	struct zt_dev *z = *(struct zt_dev **)hw->priv;
	struct ieee80211_channel *ch = NULL;
	unsigned long fl;
	int b, i;

	for (b = 0; b < NUM_NL80211_BANDS; b++) {
		struct ieee80211_supported_band *sb = hw->wiphy->bands[b];

		if (!sb)
			continue;
		if (idx < sb->n_channels) {
			ch = &sb->channels[idx];
			break;
		}
		idx -= sb->n_channels;
	}
	if (!ch)
		return -ENOENT;
	survey->channel = ch;
	if (hw->conf.chandef.chan == ch)
		survey->filled |= SURVEY_INFO_IN_USE;
	spin_lock_irqsave(&z->surv_lock, fl);
	for (i = 0; i < ARRAY_SIZE(z->surv); i++) {
		if (z->surv[i].freq != ch->center_freq)
			continue;
		survey->time = z->surv[i].time;
		survey->time_busy = z->surv[i].busy;
		survey->filled |= SURVEY_INFO_TIME | SURVEY_INFO_TIME_BUSY;
		if (z->surv[i].noise) {
			survey->noise = z->surv[i].noise;
			survey->filled |= SURVEY_INFO_NOISE_DBM;
		}
		break;
	}
	spin_unlock_irqrestore(&z->surv_lock, fl);
	return 0;
}

static void zt_v_rrm_stat(struct zt_dev *z, const u8 *p, int len)
{
	int i, n = len >= 1 ? p[0] : 0;

	for (i = 0; i < n && 0x69 + 8 * i + 4 <= len; i++) {
		u8 idx = p[0x69 + 8 * i];

		if (idx >= ARRAY_SIZE(z->tx_rate_cfg))
			continue;
		WRITE_ONCE(z->tx_rate_cfg[idx], get_unaligned_le16(p + 0x69 + 8 * i + 2));
		WRITE_ONCE(z->tx_rate_when[idx], jiffies);
	}
}

/*
 * rate_config as the vendor decodes it (FUN_140015168): format [13:11]
 * (0/1 legacy, 2/3 HT, 4 VHT, 5 HE-SU, 6 HE-MU, 7 HE-ER), bw [8:7], gi [10:9];
 * VHT/HE: nss-1 [6:4], mcs [3:0]; HT: MCS index [4:0]; legacy: index [6:0]
 * (0-3 DSSS/CCK, 4-11 OFDM).
 */
static bool zt_v_rate_info(u16 rc, struct rate_info *ri)
{
	static const u16 leg[12] = { 10, 20, 55, 110, 60, 90, 120, 180, 240, 360, 480, 540 };
	static const u8 bw[4] = {
		RATE_INFO_BW_20, RATE_INFO_BW_40, RATE_INFO_BW_80, RATE_INFO_BW_160
	};
	u8 fmt = (rc >> 11) & 7, gi = (rc >> 9) & 3;

	memset(ri, 0, sizeof(*ri));
	ri->bw = bw[(rc >> 7) & 3];
	switch (fmt) {
	case 0:
	case 1:
		if ((rc & 0x7f) >= ARRAY_SIZE(leg))
			return false;
		ri->legacy = leg[rc & 0x7f];
		ri->bw = RATE_INFO_BW_20;
		break;
	case 2:
	case 3:
		ri->flags = RATE_INFO_FLAGS_MCS;
		ri->mcs = rc & 0x1f;
		if (gi)
			ri->flags |= RATE_INFO_FLAGS_SHORT_GI;
		break;
	case 4:
		ri->flags = RATE_INFO_FLAGS_VHT_MCS;
		ri->mcs = rc & 0xf;
		ri->nss = ((rc >> 4) & 7) + 1;
		if (gi)
			ri->flags |= RATE_INFO_FLAGS_SHORT_GI;
		break;
	default:
		ri->flags = RATE_INFO_FLAGS_HE_MCS;
		ri->mcs = rc & 0xf;
		ri->nss = ((rc >> 4) & 7) + 1;
		ri->he_gi = gi > 2 ? NL80211_RATE_INFO_HE_GI_3_2 : gi;
		ri->he_dcm = !!(rc & BIT(14));
		break;
	}
	return true;
}

static void zt_v_mac_sta_statistics(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
				    struct ieee80211_sta *sta, struct station_info *si)
{
	struct zt_dev *z = *(struct zt_dev **)hw->priv;
	struct zt_sta *zs = zt_sta(sta);
	u8 idx = zs->sta_idx;

	if (!zs->valid || idx >= ARRAY_SIZE(z->tx_rate_cfg) || !READ_ONCE(z->tx_rate_when[idx]) ||
	    time_after(jiffies, READ_ONCE(z->tx_rate_when[idx]) + 3 * HZ))
		return;
	if (zt_v_rate_info(READ_ONCE(z->tx_rate_cfg[idx]), &si->txrate))
		si->filled |= BIT_ULL(NL80211_STA_INFO_TX_BITRATE);
}

static void zt_v_mac_sta_rc_update(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
				   struct ieee80211_link_sta *link_sta, u32 changed)
{
	struct ieee80211_sta *sta = link_sta->sta;
#else
				   struct ieee80211_sta *sta, u32 changed)
{
#endif
	struct zt_dev *z = zt_from_hw(hw);
	struct zt_sta *zs = zt_sta(sta);
	struct zt_rc_req *r;
	unsigned long fl;
	u8 c = (changed & IEEE80211_RC_BW_CHANGED ? ZT_RC_BW : 0) |
	       (changed & IEEE80211_RC_NSS_CHANGED ? ZT_RC_NSS : 0);

	if (!c || !zs->valid || zs->sta_idx >= ZT_FW_STAS)
		return;
	/* atomic context: keep the latest values per station, send from rc_work */
	spin_lock_irqsave(&z->tim_lock, fl);
	r = &z->rc_q[zs->sta_idx];
	if (!(z->rc_pend & BIT(zs->sta_idx)))
		r->changed = 0;
	r->vif = zt_vif(vif)->vif_idx;
	r->changed |= c;
	r->bw = sta->deflink.bandwidth;
	r->nss = sta->deflink.rx_nss ? sta->deflink.rx_nss - 1 : 0;
	z->rc_pend |= BIT(zs->sta_idx);
	spin_unlock_irqrestore(&z->tim_lock, fl);
	schedule_work(&z->rc_work);
}

static void zt_v_rc_work(struct work_struct *w)
{
	struct zt_dev *z = container_of(w, struct zt_dev, rc_work);
	struct zt_rc_req r;
	unsigned long fl;
	int i;

	for (;;) {
		spin_lock_irqsave(&z->tim_lock, fl);
		if (!z->rc_pend) {
			spin_unlock_irqrestore(&z->tim_lock, fl);
			return;
		}
		i = __ffs(z->rc_pend);
		z->rc_pend &= ~BIT(i);
		r = z->rc_q[i];
		spin_unlock_irqrestore(&z->tim_lock, fl);
		mutex_lock(&z->lock);
		if (READ_ONCE(z->alive))
			zt_v_sta_rc_update(z, r.vif, i, r.changed, r.bw, r.nss);
		mutex_unlock(&z->lock);
	}
}

/*
 * Receivers of injected frames, registered on the monitor VIF. Two reasons:
 *
 * Rate: the TX descriptor has no rate field, and the firmware sends a frame
 * without a station at the lowest rate (0x610e8ea8). A station's frames go at its
 * fixed rate (RRM_CFG_RATE_INFO type 0, 0x610ebcc2), set before the frame is handed
 * over. Frames the firmware still holds for that receiver take the new rate too,
 * and its retries may step down from the set rate.
 *
 * Block ACKs: an active monitor's MAC ACKs single frames from anyone, but answers
 * an A-MPDU only from a station in its table (STA_ADD writes it through 0x26b000bc
 * and 0x26b000c4). It also keeps each station's receive window until it is reset,
 * which BA_ADD does (0x26b00054 bit 7). Without either the peer repeats whole
 * A-MPDUs until it falls back to single frames.
 *
 * rate_config: mcs [3:0], VHT nss - 1 [6:4], bw [8:7], short GI [9] (non-HT:
 * long preamble [10]), format [13:11] (0 non-HT, 2 HT, 4 VHT).
 */
#define ZT_RATE_FMT(r)	(((r) >> 11) & 7)

static void zt_inj_drop(struct zt_dev *z, struct zt_inj *p)	/* z->lock held */
{
	u8 idx = p->sta;

	p->sta = 0xff;
	if (idx < ZT_FW_STAS && zt_v_sta_del(z, idx))
		dev_warn(&z->intf->dev, "injection: STA_DEL(%u) failed\n", idx);
}

static void zt_inj_drop_all(struct zt_dev *z)	/* z->lock held */
{
	int i;

	for (i = 0; i < ZT_INJ_PEERS; i++)
		zt_inj_drop(z, &z->inj[i]);
}

/*
 * The receiver's entry, or the one to replace. Entry 0 serves all receivers without
 * a block ACK agreement: deleting a station drops its frames, while several that do
 * not answer would fill the firmware's queue, with up to 2 s for each frame. The
 * others belong to peers with an agreement.
 */
static struct zt_inj *zt_inj_find(struct zt_dev *z, const u8 *mac, bool ba)
{
	struct zt_inj *old = &z->inj[1];
	int i;

	for (i = ba; i < ZT_INJ_PEERS; i++)
		if (z->inj[i].sta != 0xff && ether_addr_equal(z->inj[i].mac, mac))
			return &z->inj[i];
	if (!ba)
		return &z->inj[0];
	for (i = 1; i < ZT_INJ_PEERS; i++) {
		if (z->inj[i].sta == 0xff)
			return &z->inj[i];
		if (time_before(z->inj[i].used, old->used))
			old = &z->inj[i];
	}
	return old;
}

/* z->lock held */
static int zt_inj_add(struct zt_dev *z, struct zt_inj *e, const u8 *mac, bool vht)
{
	bool g5 = z->hw->conf.chandef.chan->band == NL80211_BAND_5GHZ;
	u8 p[0x30] = {}, r[3] = { 0, 0, 0xff };
	u16 rl = 0;
	int ret;

	/* the rate-control block of zt_v_sta_body() for a 2x2 receiver */
	p[0] = vht ? 4 : 2;
	p[1] = vht ? 9 : 15;				/* mcs_max */
	p[2] = g5 ? 4 : 0;				/* legacy index min, max */
	p[3] = 11;
	put_unaligned_le16(vht ? 0xfffa : 0xffff, p + 4);	/* 2 x MCS 0-9 / MCS 0-15 */
	put_unaligned_le16(g5 ? 0x0ff0 : 0x0fff, p + 8);
	p[10] = vht ? 2 : 1;				/* bw_max */
	p[11] = 1;					/* two streams */
	p[12] = 1;					/* short GI */
	put_unaligned_le32(BIT(1) | (vht ? BIT(2) : 0), p + 0x14);
	put_unaligned_le32(0xffff, p + 0x18);
	put_unaligned_le32(0xffff, p + 0x1c);
	put_unaligned_le16(0xffff, p + 0x24);
	memcpy(p + 0x26, mac, ETH_ALEN);
	p[0x2d] = z->mon_inst;
	ret = zt_v_msg(z, 0x000a, p, sizeof(p), true, r, 3, &rl);
	if (ret || rl < 3 || r[2] || r[0] >= ZT_FW_STAS) {
		dev_warn(&z->intf->dev, "injection: STA_ADD ret %d status %u\n", ret, r[2]);
		return -EIO;
	}
	e->sta = r[0];
	ether_addr_copy(e->mac, mac);
	e->rate = 0;
	e->vht = vht;
	return 0;
}

/* z->lock held; n <= 40 */
static int zt_v_mem_read(struct zt_dev *z, u32 addr, void *d, u8 n)
{
	u8 b[8], r[5 + 40];		/* CFM { u8 0; le32 len; data } */
	u16 rl = 0;
	int ret;

	put_unaligned_le32(addr, b);
	put_unaligned_le32(n, b + 4);
	ret = zt_v_msg(z, 0x0448, b, sizeof(b), true, r, 5 + n, &rl);
	if (ret || rl < 5 + n)
		return ret ? ret : -EIO;
	memcpy(d, r + 5, n);
	return 0;
}

static int zt_v_mem_write(struct zt_dev *z, u32 addr, const void *d, u8 n)
{
	u8 b[8 + 16];

	put_unaligned_le32(addr, b);
	put_unaligned_le32(n, b + 4);
	memcpy(b + 8, d, n);
	return zt_v_msg(z, 0x044a, b, 8 + n, true, NULL, 0, NULL);
}

/*
 * The firmware only notes a fixed rate (rc+134) and puts it to use when the next
 * frame is confirmed (0x610e8844): the rate goes into a table entry, all four
 * steps of the retry chain point to it, and the station's TX policy is marked
 * stale. Do the same now, so that the first frame has the rate already.
 */
#define ZT_FW_STA(n)		(0x610fa8b8 + 156 * (n))

static void zt_inj_apply(struct zt_dev *z, u8 sta)	/* z->lock held */
{
	u8 v[8], stale;
	u16 n;
	u32 rc;
	int i;

	if (zt_v_mem_read(z, ZT_FW_STA(sta) + 56, v, 4))
		return;
	rc = get_unaligned_le32(v);
	if (rc < 0x61000000 || rc >= 0x61200000 || zt_v_mem_read(z, rc + 128, v, 8))
		return;
	n = get_unaligned_le16(v);		/* table entries, 10 bytes each from +4 */
	if (!n || n > 6 || get_unaligned_le16(v + 6) == 0xffff)
		return;				/* the rate was refused */
	n--;
	if (zt_v_mem_write(z, rc + 4 + 10 * n + 6, v + 6, 2))
		return;
	for (i = 0; i < 4; i++)
		put_unaligned_le16(n, v + 2 * i);
	if (zt_v_mem_write(z, rc + 74, v, 8) ||
	    zt_v_mem_read(z, ZT_FW_STA(sta) + 66, &stale, 1))
		return;
	stale |= 1;
	zt_v_mem_write(z, ZT_FW_STA(sta) + 66, &stale, 1);
}

/* .tx: the rate_config an injected frame asks for, 0 = none or the lowest rate */
static u16 zt_inj_rate(struct zt_dev *z, const struct sk_buff *skb,
		       const struct ieee80211_tx_info *info)
{
	const struct ieee80211_tx_rate *r = &info->control.rates[0];
	const struct ieee80211_hdr *h = (const void *)skb->data;
	enum nl80211_chan_width cw = z->hw->conf.chandef.width;
	u8 low = info->band == NL80211_BAND_5GHZ ? 4 : 0;
	u16 c, bw = 0;

	if (READ_ONCE(z->mon_inst) == 0xff || !(info->flags & IEEE80211_TX_CTL_INJECTED) ||
	    !(info->control.flags & IEEE80211_TX_CTRL_RATE_INJECT) || r->idx < 0 ||
	    skb->len < 24 || is_multicast_ether_addr(h->addr1))
		return 0;
	if (!(r->flags & (IEEE80211_TX_RC_VHT_MCS | IEEE80211_TX_RC_MCS)))
		return r->idx && r->idx + low <= 11 ? BIT(10) | (r->idx + low) : 0;
	if (r->flags & IEEE80211_TX_RC_VHT_MCS) {
		u8 mcs = ieee80211_rate_get_vht_mcs(r), nss = ieee80211_rate_get_vht_nss(r);

		if (mcs > 9 || nss > 2)
			return 0;
		c = 4 << 11 | (nss - 1) << 4 | mcs;
	} else {
		if (r->idx > 15)
			return 0;
		c = 2 << 11 | r->idx;
	}
	if (r->flags & IEEE80211_TX_RC_80_MHZ_WIDTH)
		bw = 2;
	else if (r->flags & IEEE80211_TX_RC_40_MHZ_WIDTH)
		bw = 1;
	bw = min_t(u16, bw, cw == NL80211_CHAN_WIDTH_80 ? 2 : cw == NL80211_CHAN_WIDTH_40 ? 1 : 0);
	return c | bw << 7 | (r->flags & IEEE80211_TX_RC_SHORT_GI ? BIT(9) : 0);
}

static int zt_v_ba_add(struct zt_dev *z, u8 sta, u8 type, u8 tid, u16 bufsz, u16 ssn, u8 *st);

/* the ADDBA response that accepts an agreement with the monitor's own MAC */
static bool zt_inj_is_ba(struct zt_dev *z, const struct sk_buff *skb)
{
	const struct ieee80211_mgmt *g = (const void *)skb->data;

	return ieee80211_is_action(g->frame_control) &&
	       skb->len >= offsetofend(struct ieee80211_mgmt, u.action.u.addba_resp.timeout) &&
	       g->u.action.category == WLAN_CATEGORY_BACK &&
	       g->u.action.u.addba_resp.action_code == WLAN_ACTION_ADDBA_RESP &&
	       !g->u.action.u.addba_resp.status &&
	       ether_addr_equal(g->sa, z->mon_vif->addr);
}

/* the peer will send A-MPDUs from a new starting number */
static void zt_inj_ba(struct zt_dev *z, const struct sk_buff *skb, u8 sta)
{
	const struct ieee80211_mgmt *g = (const void *)skb->data;
	u16 cap = le16_to_cpu(g->u.action.u.addba_resp.capab);
	u8 st = 0xff;

	if (zt_v_ba_add(z, sta, 1, (cap & IEEE80211_ADDBA_PARAM_TID_MASK) >> 2,
			(cap & IEEE80211_ADDBA_PARAM_BUF_SIZE_MASK) >> 6, 0, &st) || st)
		dev_warn(&z->intf->dev, "injection: BA_ADD status %u\n", st);
}

/* tx_work, before the descriptor is built: receiver and rate into the firmware */
static void zt_inj_prepare(struct zt_dev *z, struct sk_buff *skb)
{
	const struct ieee80211_hdr *h = (const void *)skb->data;
	struct zt_txmeta *m = ZT_TXM(skb);
	struct zt_inj *p;
	bool vht, known, ba;
	u8 b[13] = {};
	u16 rate = 0;

	if (!ZT_TXM_OK(skb) || !(m->fl & ZT_TXF_PEER))
		return;
	if (m->fl & ZT_TXF_RATE) {
		rate = m->w18 & 0xffff;
		m->w18 &= 0xffff0000;
	}
	m->fl &= ~(ZT_TXF_RATE | ZT_TXF_PEER);
	vht = ZT_RATE_FMT(rate) == 4;

	mutex_lock(&z->lock);
	if (!READ_ONCE(z->alive) || z->mon_inst == 0xff ||
	    !z->hw->conf.chandef.chan)
		goto out;
	ba = zt_inj_is_ba(z, skb);
	if (!rate && !ba)
		goto out;
	p = zt_inj_find(z, h->addr1, ba);
	known = p->sta != 0xff && ether_addr_equal(p->mac, h->addr1);
	p->used = jiffies;
	if (known && (!rate || p->rate == rate)) {
		if (rate)
			m->sta = p->sta;
		if (ba)
			zt_inj_ba(z, skb, p->sta);
		goto out;
	}
	zt_v_txe_flush(z);		/* what is collected goes at the old rate */
	/* one entry for each address */
	if (!known && ba && z->inj[0].sta != 0xff && ether_addr_equal(z->inj[0].mac, h->addr1))
		zt_inj_drop(z, &z->inj[0]);
	/* a VHT station takes no HT rate (0x610e7d5a) */
	if (!known || (rate && vht != p->vht)) {
		zt_inj_drop(z, p);
		if (zt_inj_add(z, p, h->addr1, vht))
			goto out;
	}
	if (ba)
		zt_inj_ba(z, skb, p->sta);
	if (!rate)
		goto out;
	b[2] = p->sta;
	b[6] = ZT_RATE_FMT(rate);
	b[7] = rate & 0xf;
	b[8] = (rate >> 7) & 3;
	if (vht) {
		b[9] = (rate >> 4) & 7;
		b[10] = (rate >> 9) & 1;
	} else {
		b[9] = b[6] ? (rate >> 9) & 1 : (rate >> 10) & 1;
	}
	if (zt_v_msg(z, 0x0500, b, sizeof(b), true, NULL, 0, NULL)) {
		dev_warn(&z->intf->dev, "injection: no CFM for the rate\n");
		zt_inj_drop(z, p);
		goto out;
	}
	zt_inj_apply(z, p->sta);
	p->rate = rate;
	m->sta = p->sta;
out:
	mutex_unlock(&z->lock);
}

/*
 * A further VIF's MAC must match the first one's outside this mask (0x610d8488);
 * only the first four bytes have one. Bits 1 and 2 of the first byte give the
 * addresses in z->macs.
 */
#define ZT_REG_MAC_LOW_MASK	0x26b00018
#define ZT_MAC_MASK		0x06

static void zt_v_mac_mask(struct zt_dev *z)	/* z->lock held */
{
	u8 b[12];

	put_unaligned_le32(ZT_REG_MAC_LOW_MASK, b);
	put_unaligned_le32(4, b + 4);
	put_unaligned_le32(ZT_MAC_MASK, b + 8);
	if (zt_v_msg(z, 0x0442, b, sizeof(b), true, NULL, 0, NULL))
		dev_warn(&z->intf->dev, "MAC address mask: no CFM, one interface only\n");
}

static void zt_v_tx_beacon(struct zt_dev *z, struct ieee80211_vif *vif);
static void zt_v_fw_bcn_renew(struct zt_dev *z);

/*
 * No more beacons for vif. If the firmware sent them, it takes over the other AP:
 * true, and the caller calls zt_v_fw_bcn_renew() without z->lock.
 */
static bool zt_v_bcn_stop(struct zt_dev *z, struct ieee80211_vif *vif)
{
	struct ieee80211_vif *other = z->bcn_vif;
	u8 v = zt_vif(vif)->vif_idx;

	clear_bit(v, &z->bcn_map);
	if (other == vif) {
		WRITE_ONCE(z->bcn_vif, NULL);
		return false;
	}
	if (z->fw_bcn_vif != v)
		return false;
	WRITE_ONCE(z->bcn_vif, NULL);
	WRITE_ONCE(z->fw_bcn_vif, other ? zt_vif(other)->vif_idx : 0xff);
	return other;
}

static int zt_mac_add_interface(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	struct zt_dev *z = zt_from_hw(hw);
	u8 type = zt_fw_vif_type(vif->type);
	u8 req[8], resp[64];
	u16 rlen = 0;
	int ret = 0;

	dev_dbg(&z->intf->dev, "mac80211: add_interface type=%d addr=%pM\n",
		vif->type, vif->addr);
	/*
	 * The firmware filters the BSS's beacons, so mac80211 cannot watch the
	 * signal itself: thresholds go to the firmware (CFG_RSSI 0x004c) and come
	 * back as 0x0203. Without SUPPORTS_CQM_RSSI mac80211 refuses CQM on a
	 * BEACON_FILTER vif (cfg.c ieee80211_set_cqm_rssi_config).
	 */
	if (vif->type == NL80211_IFTYPE_STATION)
		vif->driver_flags |= IEEE80211_VIF_BEACON_FILTER |
				     IEEE80211_VIF_SUPPORTS_CQM_RSSI;
	if (!READ_ONCE(z->alive))
		return 0;
	mutex_lock(&z->lock);
	/*
	 * The firmware takes one monitor. An active one (with a MAC to ACK for)
	 * replaces mac80211's plain one, which receives without a VIF too.
	 */
	if (type == 4 && z->mon_inst != 0xff) {
		zt_inj_drop_all(z);
		if (zt_cmd_fifo(z, 0x0008, &z->mon_inst, 1, 0x0009, 1000))
			dev_warn(&z->intf->dev, "MM_REMOVE_IF(%u): no CFM\n", z->mon_inst);
		zt_vif(z->mon_vif)->vif_idx = 0xff;
		WRITE_ONCE(z->mon_inst, 0xff);
	}
	/* MM_ADD_IF_REQ 0x0006 { u8 type; u8 mac[6]; u8 p2p } (packed, ztop path) */
	req[0] = type;
	memcpy(req + 1, vif->addr, 6);
	req[7] = vif->p2p;
	ret = zt_cmd_fifo_resp(z, 0x0006, req, 8, 0x0007, 1000, resp, sizeof(resp), &rlen);
	if (ret || rlen < 2 || resp[1]) {
		dev_warn(&z->intf->dev, "MM_ADD_IF type %u %pM failed: ret %d rlen %u cfm %*ph\n",
			 type, vif->addr, ret, rlen, min_t(int, rlen, 8), resp);
		ret = -EIO;
		goto out;
	}
	if (type == 4) {
		z->mon_vif = vif;
		WRITE_ONCE(z->mon_inst, resp[0]);
	}
	zt_v_mac_mask(z);
	z->fw_vif_inst = resp[0];
	zt_vif(vif)->vif_idx = resp[0];
	dev_dbg(&z->intf->dev, "fw vif: type %u inst %u\n", type, resp[0]);
out:
	mutex_unlock(&z->lock);
	if (!ret && type == 2)
		zt_v_fw_bcn_renew(z);
	return ret;
}

static void zt_mac_remove_interface(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	struct zt_dev *z = zt_from_hw(hw);

	dev_dbg(&z->intf->dev, "mac80211: remove_interface\n");
	if (vif->type == NL80211_IFTYPE_AP) {
		bool renew;

		mutex_lock(&z->lock);
		renew = zt_v_bcn_stop(z, vif);
		mutex_unlock(&z->lock);
		if (renew)
			zt_v_fw_bcn_renew(z);
		if (!READ_ONCE(z->bcn_map))
			hrtimer_cancel(&z->bcn_timer);
		cancel_work_sync(&z->tick_work);
		cancel_work_sync(&z->bcn_work);
	}
	if (!READ_ONCE(z->alive))
		return;
	/* rwnx_ops_remove_interface (FUN_140001360): MM_REMOVE_IF(vif_idx) */
	mutex_lock(&z->lock);
	if (zt_vif(vif)->vif_idx == 0xff) {	/* add_interface gave its VIF away */
		mutex_unlock(&z->lock);
		return;
	}
	if (zt_vif(vif)->vif_idx == z->mon_inst) {
		zt_inj_drop_all(z);
		WRITE_ONCE(z->mon_inst, 0xff);
	}
	if (zt_cmd_fifo(z, 0x0008, &zt_vif(vif)->vif_idx, 1, 0x0009, 1000))
		dev_warn(&z->intf->dev, "MM_REMOVE_IF(%u): no CFM\n", zt_vif(vif)->vif_idx);
	else
		dev_dbg(&z->intf->dev, "remove a vif, vif_idx=%u\n", zt_vif(vif)->vif_idx);
	mutex_unlock(&z->lock);
}

static int zt_set_chandef(struct zt_dev *z, const struct cfg80211_chan_def *cd)
{
	static const u8 bw2chnl[] = {
		[NL80211_CHAN_WIDTH_20_NOHT] = 0, [NL80211_CHAN_WIDTH_20] = 0,
		[NL80211_CHAN_WIDTH_40] = 1, [NL80211_CHAN_WIDTH_80] = 2,
		[NL80211_CHAN_WIDTH_80P80] = 4, [NL80211_CHAN_WIDTH_160] = 3,
	};
	struct ieee80211_channel *c = cd->chan;
	u8 b[12];

	memset(b, 0, sizeof(b));
	b[0] = c->band;
	b[1] = cd->width < ARRAY_SIZE(bw2chnl) ? bw2chnl[cd->width] : 0;
	put_unaligned_le16(c->center_freq, b + 2);
	put_unaligned_le16(cd->center_freq1, b + 4);
	put_unaligned_le16(cd->center_freq2, b + 6);
	put_unaligned_le16(((c->flags & IEEE80211_CHAN_NO_IR) ? 1 : 0) |
			   ((c->flags & IEEE80211_CHAN_RADAR) ? 4 : 0), b + 8);
	b[10] = min(c->max_power, 127);
	b[11] = 0;
	return zt_cmd_fifo(z, 0x0010, b, sizeof(b), 0x0011, 1000);
}

/*
 * Both .tx and .wake_tx_queue may run in softirq context and cannot call
 * usb_bulk_msg(), so they only queue; tx_work (process context) does the
 * USB submission.
 */

/*
 * FUN_1400720f8 + FUN_140009658: host id 1..31 for frames needing a firmware confirm.
 * Plain data (bulk) leaves 24..31 to management, null and EAPOL frames.
 */
static u8 zt_v_hid_get(struct zt_dev *z, struct sk_buff *skb, bool bulk)
{
	struct sk_buff *stale = NULL;
	unsigned long fl;
	u8 id = 0, max = bulk ? 23 : 31;
	int i;

	spin_lock_irqsave(&z->hid_lock, fl);
	for (i = 0; i < max; i++) {
		u8 k = 1 + (z->hid_next + i) % max;

		if (z->hid_skb[k] && z->hid_st[k] == ZT_HID_WAIT &&
		    time_after(jiffies, z->hid_when[k] + ZT_HID_TMO)) {
			stale = z->hid_skb[k];	/* report never came: not acked */
			z->hid_skb[k] = NULL;
		}
		if (!z->hid_skb[k]) {
			z->hid_skb[k] = skb;
			z->hid_st[k] = ZT_HID_TX;
			z->hid_next = k;
			id = k;
			break;
		}
	}
	spin_unlock_irqrestore(&z->hid_lock, fl);
	if (stale) {
		ieee80211_tx_info_clear_status(IEEE80211_SKB_CB(stale));
		IEEE80211_SKB_CB(stale)->status.rates[0].idx = -1;
		ieee80211_tx_status_irqsafe(z->hw, stale);	/* says nothing about the station */
	}
	return id;
}

static void zt_v_hid_put(struct zt_dev *z, struct sk_buff *skb)
{
	struct zt_txmeta *m = ZT_TXM(skb);
	unsigned long fl;

	if (m->valid != ZT_TXM_MAGIC || !m->hid || m->hid > 31)
		return;
	spin_lock_irqsave(&z->hid_lock, fl);
	if (z->hid_skb[m->hid] == skb)
		z->hid_skb[m->hid] = NULL;
	spin_unlock_irqrestore(&z->hid_lock, fl);
}

/* failed send: give the host id back, then free */
static void zt_v_free(struct zt_dev *z, struct ieee80211_hw *hw, struct sk_buff *skb)
{
	zt_v_hid_put(z, skb);
	ieee80211_free_txskb(hw, skb);
}

/*
 * none_tx_status (FUN_1400156f0), the tx_status of the vendor's no-op rate
 * controller "ztop_none_rc": the firmware picks the rates, the host only opens
 * BA sessions -- ieee80211_start_tx_ba_session(sta, tid, 5000) for acked unicast
 * QoS data, not EAPOL, to an HT peer. Linux equivalent of an empty get_rate is
 * HAS_RATE_CONTROL, under which mac80211 starts no BA sessions itself.
 */
static void zt_v_ba_kick(struct ieee80211_hw *hw, struct sk_buff *skb)
{
	struct ieee80211_hdr *h = (void *)skb->data;
	struct ieee80211_sta *sta;
	u8 tid;

	if (!ieee80211_hw_check(hw, AMPDU_AGGREGATION) || skb->len < 26 ||
	    !ieee80211_is_data_qos(h->frame_control) || is_multicast_ether_addr(h->addr1) ||
	    skb->protocol == cpu_to_be16(ETH_P_PAE))
		return;
	tid = ieee80211_get_tid(h);
	if (tid >= IEEE80211_NUM_TIDS)
		return;
	rcu_read_lock();
	sta = ieee80211_find_sta_by_ifaddr(hw, h->addr1, h->addr2);
	if (sta && sta->deflink.ht_cap.ht_supported &&
	    !test_and_set_bit(tid, &zt_sta(sta)->ba_tried)) {
		struct zt_dev *z = zt_from_hw(hw);
		unsigned long fl;

		spin_lock_irqsave(&z->ba_lock, fl);
		if (z->ba_n < ARRAY_SIZE(z->ba_q)) {
			memcpy(z->ba_q[z->ba_n].a1, h->addr1, ETH_ALEN);
			memcpy(z->ba_q[z->ba_n].a2, h->addr2, ETH_ALEN);
			z->ba_q[z->ba_n++].tid = tid;
			schedule_work(&z->ba_work);
		} else {
			clear_bit(tid, &zt_sta(sta)->ba_tried);
		}
		spin_unlock_irqrestore(&z->ba_lock, fl);
	}
	rcu_read_unlock();
}

static void zt_v_ba_work(struct work_struct *w)
{
	struct zt_dev *z = container_of(w, struct zt_dev, ba_work);
	unsigned long fl;

	for (;;) {
		struct ieee80211_sta *sta;
		u8 a1[ETH_ALEN], a2[ETH_ALEN], tid;

		spin_lock_irqsave(&z->ba_lock, fl);
		if (!z->ba_n) {
			spin_unlock_irqrestore(&z->ba_lock, fl);
			return;
		}
		z->ba_n--;
		memcpy(a1, z->ba_q[z->ba_n].a1, ETH_ALEN);
		memcpy(a2, z->ba_q[z->ba_n].a2, ETH_ALEN);
		tid = z->ba_q[z->ba_n].tid;
		spin_unlock_irqrestore(&z->ba_lock, fl);
		rcu_read_lock();
		sta = ieee80211_find_sta_by_ifaddr(z->hw, a1, a2);
		if (sta && ieee80211_start_tx_ba_session(sta, tid, 5000))
			clear_bit(tid, &zt_sta(sta)->ba_tried);
		rcu_read_unlock();
	}
}

/*
 * Reports set the station's state; A-MPDU members, which have none, follow it:
 * two failed reports in a row count as "not received" until one succeeds.
 */
static bool zt_v_ack_track(struct ieee80211_hw *hw, struct sk_buff *skb, bool acked, bool report)
{
	const struct ieee80211_hdr *h = (const void *)skb->data;
	struct ieee80211_sta *sta;

	if (skb->len < 24 || !ieee80211_is_data(h->frame_control) ||
	    is_multicast_ether_addr(h->addr1))
		return acked;
	rcu_read_lock();
	sta = ieee80211_find_sta_by_ifaddr(hw, h->addr1, h->addr2);
	if (sta) {
		u8 n = READ_ONCE(zt_sta(sta)->ack_fails);

		if (report)
			WRITE_ONCE(zt_sta(sta)->ack_fails, acked ? 0 : min(n + 1, 2));
		else if (n >= 2)
			acked = false;
	}
	rcu_read_unlock();
	return acked;
}

static void zt_v_status(struct ieee80211_hw *hw, struct sk_buff *skb, bool acked, bool ampdu)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	bool report = ZT_TXM_OK(skb) && ZT_TXM(skb)->hid;

	if (report || ampdu)
		acked = zt_v_ack_track(hw, skb, acked, report);

	if (acked)
		zt_v_ba_kick(hw, skb);

	ieee80211_tx_info_clear_status(info);
	info->status.rates[0].idx = -1;
	if (acked)
		info->flags |= IEEE80211_TX_STAT_ACK;
	if (ampdu) {
		info->flags |= IEEE80211_TX_STAT_AMPDU;
		info->status.ampdu_len = 1;
		info->status.ampdu_ack_len = acked;
	}
	ieee80211_tx_status_irqsafe(hw, skb);
}

/* FUN_1400179e0: { u8 n; n x { u8 host_id; u8 acked } } */
static void zt_v_ack_report(struct zt_dev *z, const u8 *p, int len)
{
	int i, n = len >= 1 ? p[0] : 0;

	z->ackrep_cnt++;
	for (i = 0; i < n && 1 + 2 * i + 1 < len; i++) {
		u8 id = p[1 + 2 * i], ack = p[2 + 2 * i];
		struct sk_buff *skb = NULL;
		unsigned long fl;

		if (!id || id > 31)
			continue;
		spin_lock_irqsave(&z->hid_lock, fl);
		if (z->hid_st[id] == ZT_HID_WAIT) {
			skb = z->hid_skb[id];
			z->hid_skb[id] = NULL;
		} else if (z->hid_skb[id]) {	/* zt_tx_report_status() finishes it */
			z->hid_st[id] = ack ? ZT_HID_ACKED : ZT_HID_FAILED;
		}
		spin_unlock_irqrestore(&z->hid_lock, fl);
		if (skb)
			zt_v_status(z->hw, skb, ack != 0,
				    ZT_TXM(skb)->fl & ZT_TXF_AMPDU);
	}
}

/* A block ack request that zt_tx_bar() sends */
static bool zt_is_bar(struct zt_dev *z, const struct sk_buff *skb)
{
	return z->fw_fixed && skb->len >= 20 && (skb->data[0] & 0xfc) == 0x84;
}

/* .tx: FUN_140008ec8 metadata, kept in the skb until the descriptor is built */
static void zt_v_tx_meta(struct zt_dev *z, struct ieee80211_sta *sta, struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ieee80211_vif *vif = info->control.vif;
	struct ieee80211_key_conf *k = info->control.hw_key;
	struct zt_txmeta m = { .valid = ZT_TXM_MAGIC };
	u16 fc = skb->len >= 2 ? get_unaligned_le16(skb->data) : 0;

	BUILD_BUG_ON(sizeof(struct zt_txmeta) > sizeof(info->control.rates));
	m.vif = vif && zt_vif(vif)->vif_idx != 0xff ? zt_vif(vif)->vif_idx : z->fw_vif_inst;
	m.sta = (sta && zt_sta(sta)->valid) ? zt_sta(sta)->sta_idx : 0xff;
	m.qn = skb_get_queue_mapping(skb) & 3;		/* VO0 VI1 BE2 BK3 */
	/*
	 * An injected beacon is one frame to send: queue 4 would make it the
	 * firmware's beacon template (0x610d1d80) and never transmit it.
	 */
	if ((info->flags & IEEE80211_TX_CTL_INJECTED) && (fc & 0xfc) == 0x80)
		m.qn |= 5 << 4;
	m.tid = skb->priority & 0xf;
	if (k) {
		m.fl |= ZT_TXF_HWKEY;
		m.icv = k->icv_len;
	}
	if (info->flags & IEEE80211_TX_CTL_AMPDU)
		m.fl |= ZT_TXF_AMPDU;
	if (info->flags & IEEE80211_TX_CTL_NO_ACK)
		m.fl |= ZT_TXF_NOACK;
	if ((info->flags & IEEE80211_TX_CTL_NO_CCK_RATE) && info->band == NL80211_BAND_2GHZ)
		m.fl |= ZT_TXF_NOCCK;
	/*
	 * A frame without a station goes at the band's lowest rate; an injected
	 * OFDM/HT/VHT rate gets at least OFDM (6 Mbit/s) then, see zt_inj_rate().
	 */
	if ((info->flags & IEEE80211_TX_CTL_INJECTED) && info->band == NL80211_BAND_2GHZ &&
	    (info->control.flags & IEEE80211_TX_CTRL_RATE_INJECT) &&
	    ((info->control.rates[0].flags & (IEEE80211_TX_RC_MCS | IEEE80211_TX_RC_VHT_MCS)) ||
	     info->control.rates[0].idx > 3))
		m.fl |= ZT_TXF_NOCCK;
	m.w18 = (sta && zt_sta(sta)->valid && sta->deflink.vht_cap.vht_supported) ?
		(u32)zt_sta(sta)->paid_gid << 16 : 0x003f0000;
	if (m.sta == 0xff && (info->flags & IEEE80211_TX_CTL_INJECTED) &&
	    READ_ONCE(z->mon_inst) != 0xff && skb->len >= 24 &&
	    !is_multicast_ether_addr(((const struct ieee80211_hdr *)skb->data)->addr1)) {
		u16 rate = zt_inj_rate(z, skb, info);

		m.fl |= ZT_TXF_PEER;

		if (rate) {
			m.fl |= ZT_TXF_RATE;
			m.w18 |= rate;
		}
	}
	/*
	 * The fw reports host-id frames in 0x0211 unless they go out in an A-MPDU
	 * (0x610d1452). The vendor asks for management and null frames only, and
	 * calls data ACKed once it is on USB; here unicast data is asked for too.
	 *
	 * In a BA session one frame per ZT_ACK_SAMPLE, and each one user space wants
	 * a status for, goes out on its own to get a report. The firmware expects such
	 * gaps in the A-MPDU window: it lets the frames in flight finish and restarts
	 * the window at the next number (0x610dfc84, 0x610d281a).
	 */
	if (ack_rep && sta && (m.fl & (ZT_TXF_AMPDU | ZT_TXF_NOACK)) == ZT_TXF_AMPDU &&
	    ((info->flags & IEEE80211_TX_CTL_REQ_TX_STATUS) ||
	     time_after(jiffies, READ_ONCE(zt_sta(sta)->ack_when) + ZT_ACK_SAMPLE))) {
		m.hid = zt_v_hid_get(z, skb, false);
		if (m.hid) {
			m.fl &= ~ZT_TXF_AMPDU;
			WRITE_ONCE(zt_sta(sta)->ack_when, jiffies);
		}
	} else if (!(m.fl & (ZT_TXF_NOACK | ZT_TXF_AMPDU)) && ack_rep && !zt_is_bar(z, skb)) {
		bool data = (fc & 0x0c) == 0x08 && !(fc & 0x40);

		if ((info->flags & IEEE80211_TX_CTL_INJECTED) ||
		    (data && skb->len >= 24 && !is_multicast_ether_addr(skb->data + 4)) ||
		    ((fc & 0x0c) == 0x08 && (fc & 0x40)) ||		/* (QoS) null */
		    ((fc & 0x0c) == 0 && (fc & 0xf0) != 0x40 && (fc & 0xf0) != 0x50))
			m.hid = zt_v_hid_get(z, skb, data &&
				!(info->flags & (IEEE80211_TX_CTL_REQ_TX_STATUS |
						 IEEE80211_TX_CTL_INJECTED)));
	}
	memcpy(info->control.rates, &m, sizeof(m));
}

static int zt_v_tx_skb(struct zt_dev *z, struct sk_buff *skb)
{
	int ret;

	z->tx_meta = ZT_TXM_OK(skb) ? ZT_TXM(skb) : NULL;
	ret = zt_tx_frame(z, skb->data, skb->len);
	z->tx_meta = NULL;
	return ret;
}

static void zt_tx_report_status(struct zt_dev *z, struct ieee80211_hw *hw,
				struct sk_buff *skb, bool legacy)
{
	if (ZT_TXM_OK(skb)) {
		struct zt_txmeta *m = ZT_TXM(skb);

		if (m->hid) {		/* MM_ACK_REPORT_IND reports it */
			unsigned long fl;
			u8 id = m->hid, st;

			spin_lock_irqsave(&z->hid_lock, fl);
			st = z->hid_st[id];
			if (st == ZT_HID_TX) {
				z->hid_st[id] = ZT_HID_WAIT;
				z->hid_when[id] = jiffies;
			} else {
				z->hid_skb[id] = NULL;
			}
			spin_unlock_irqrestore(&z->hid_lock, fl);
			if (st != ZT_HID_TX)
				zt_v_status(hw, skb, st == ZT_HID_ACKED, m->fl & ZT_TXF_AMPDU);
			return;
		}
		/* FUN_14000a070 at USB completion: acked unless NO_ACK */
		zt_v_status(hw, skb, !(m->fl & ZT_TXF_NOACK), m->fl & ZT_TXF_AMPDU);
		return;
	}
	if (legacy)
		dev_kfree_skb_any(skb);
	else
		ieee80211_free_txskb(hw, skb);
}

/*
 * Vendor TX engine. FUN_140030a04 (TX thread) / FUN_14003120c (append):
 * every txu on USB queue <= 3 goes into one of 32 aggregate buffers of 0x2000;
 * at most 8 txus each, a 16-byte gap before every unit but the first, each unit
 * advancing roundup8(8 + 28 + mpdu + icv); transfer limit 6344. Flush before an
 * append when it won't fit, the USB queue differs from the first unit's, or the
 * queue is > 3 (sent alone); after it when off >= 6344 - 0x58, 8 units, or the
 * unit is VIP; and whenever the queue drains. ZLP on max-packet multiples.
 * FUN_140031854: stop all mac80211 queues at 128 txus in flight, wake at 64
 * (thresholds 0x380/0x3c0 of a 1024-entry pool, FUN_140003ee0, one vif).
 */
#define ZT_TXE_N	32
#define ZT_TXE_BUF	0x2000
#define ZT_TXE_LIMIT	6344
#define ZT_TXE_UNITS	8
#define ZT_TXE_STOP	128
#define ZT_TXE_WAKE	64

struct zt_txe {
	struct zt_dev *z;
	struct urb *urb;
	u8 *buf;
	int off, n, idx;
	u8 q;
	struct sk_buff *skb[ZT_TXE_UNITS];
};

/* FUN_1400092f0: TID -> USB queue; non-QoS frames are "other" (5), inferred */
static u8 zt_v_usbq(const struct sk_buff *skb)
{
	static const u8 map[8] = { 2, 3, 3, 2, 1, 1, 0, 0 };
	const struct ieee80211_hdr *h = (const void *)skb->data;

	if (skb->len < 26 || !ieee80211_is_data_qos(h->frame_control))
		return 5;
	return map[ieee80211_get_tid((struct ieee80211_hdr *)h) & 7];
}

static void zt_v_txe_done(struct urb *urb)
{
	struct zt_txe *e = urb->context;
	struct zt_dev *z = e->z;
	unsigned long fl;
	int i, n = e->n;

	for (i = 0; i < n; i++) {
		if (urb->status) {
			z->tx_dropped++;
			zt_v_free(z, z->hw, e->skb[i]);
		} else {
			zt_tx_report_status(z, z->hw, e->skb[i], true);
		}
		e->skb[i] = NULL;
	}
	if (urb->status && urb->status != -ENOENT && urb->status != -ECONNRESET &&
	    urb->status != -ESHUTDOWN)
		z->txe_err++;
	e->n = 0;
	e->off = 0;
	spin_lock_irqsave(&z->txe_lock, fl);
	set_bit(e->idx, &z->txe_free);
	if (atomic_sub_return(n, &z->txe_inflight) <= ZT_TXE_WAKE && z->txe_stopped) {
		z->txe_stopped = false;
		ieee80211_wake_queues(z->hw);
	}
	spin_unlock_irqrestore(&z->txe_lock, fl);
	wake_up(&z->txe_wait);
}

static void zt_v_txe_flush(struct zt_dev *z)
{
	struct zt_txe *e = z->txe_cur;
	int ret;

	if (!e)
		return;
	z->txe_cur = NULL;
	if (!e->n) {
		set_bit(e->idx, &z->txe_free);
		return;
	}
	usb_fill_bulk_urb(e->urb, z->udev, usb_sndbulkpipe(z->udev, EP_TX_NUM),
			  e->buf, e->off, zt_v_txe_done, e);
	e->urb->transfer_flags |= URB_ZERO_PACKET;
	usb_anchor_urb(e->urb, &z->txe_anchor);
	z->txe_xfers++;
	if (e->n > 1)
		z->txe_multi++;
	ret = usb_submit_urb(e->urb, GFP_KERNEL);
	if (ret) {
		usb_unanchor_urb(e->urb);
		e->urb->status = ret;
		zt_v_txe_done(e->urb);
	}
}

static struct zt_txe *zt_v_txe_get(struct zt_dev *z)
{
	int i;

	for (;;) {
		i = find_first_bit(&z->txe_free, ZT_TXE_N);
		if (i < ZT_TXE_N && test_and_clear_bit(i, &z->txe_free))
			return &z->txe[i];
		if (!READ_ONCE(z->alive))
			return NULL;
		wait_event_timeout(z->txe_wait,
				   find_first_bit(&z->txe_free, ZT_TXE_N) < ZT_TXE_N ||
				   !READ_ONCE(z->alive), HZ);
	}
}

/* FUN_14003120c: append one txu (caller holds z->lock; tx_work context) */
static int zt_v_txe_add(struct zt_dev *z, struct sk_buff *skb)
{
	struct zt_txmeta *m = ZT_TXM(skb);
	int ulen = 8 + TX_DESC_LEN + skb->len, step = round_up(ulen + m->icv, 8);
	u8 q = zt_v_usbq(skb);
	struct zt_txe *e = z->txe_cur;
	unsigned long fl;
	int at, ret;

	if (e && e->n && (e->off + ulen + 16 >= ZT_TXE_LIMIT || q != e->q || q > 3))
		zt_v_txe_flush(z);
	e = z->txe_cur;
	if (!e) {
		e = zt_v_txe_get(z);
		if (!e)
			return -ENODEV;
		e->n = 0;
		e->off = 0;
		e->q = q;
		z->txe_cur = e;
	}
	at = e->n ? e->off + 16 : 0;
	if (at + step > ZT_TXE_BUF)
		return -EMSGSIZE;
	if (at > e->off)
		memset(e->buf + e->off, 0, at - e->off);
	z->tx_meta = m;
	ret = zt_tx_build(z, e->buf, ZT_TXE_BUF, at, skb->data, skb->len);
	z->tx_meta = NULL;
	if (ret < 0)
		return ret;
	if (ret < at + step)
		memset(e->buf + ret, 0, at + step - ret);
	e->skb[e->n++] = skb;
	e->off = at + step;
	z->txe_units++;
	spin_lock_irqsave(&z->txe_lock, fl);
	if (atomic_inc_return(&z->txe_inflight) >= ZT_TXE_STOP && !z->txe_stopped) {
		z->txe_stopped = true;
		ieee80211_stop_queues(z->hw);
	}
	spin_unlock_irqrestore(&z->txe_lock, fl);
	if (e->off >= ZT_TXE_LIMIT - 0x58 || e->n == ZT_TXE_UNITS || q > 3 ||
	    (e->buf[at + 8 + 0x0a] & 0x20))
		zt_v_txe_flush(z);
	return 0;
}

static int zt_v_txe_init(struct zt_dev *z)
{
	int i;

	spin_lock_init(&z->txe_lock);
	init_waitqueue_head(&z->txe_wait);
	init_usb_anchor(&z->txe_anchor);
	z->txe = kcalloc(ZT_TXE_N, sizeof(*z->txe), GFP_KERNEL);
	if (!z->txe)
		return -ENOMEM;
	for (i = 0; i < ZT_TXE_N; i++) {
		struct zt_txe *e = &z->txe[i];

		e->z = z;
		e->idx = i;
		e->urb = usb_alloc_urb(0, GFP_KERNEL);
		e->buf = kmalloc(ZT_TXE_BUF, GFP_KERNEL);
		if (!e->urb || !e->buf)
			return -ENOMEM;
		set_bit(i, &z->txe_free);
	}
	return 0;
}

static void zt_v_txe_kill(struct zt_dev *z)
{
	if (z->txe)
		usb_kill_anchored_urbs(&z->txe_anchor);
}

static void zt_v_txe_free(struct zt_dev *z)
{
	int i;

	if (!z->txe)
		return;
	for (i = 0; i < ZT_TXE_N; i++) {
		usb_free_urb(z->txe[i].urb);
		kfree(z->txe[i].buf);
	}
	kfree(z->txe);
	z->txe = NULL;
}

static void zt_v_txe_flush_l(struct zt_dev *z)
{
	if (!z->txe_cur)
		return;
	mutex_lock(&z->lock);
	zt_v_txe_flush(z);
	mutex_unlock(&z->lock);
}

static void zt_tx_one(struct zt_dev *z, struct ieee80211_hw *hw, struct sk_buff *skb,
		      bool legacy)
{
	if (z->txe && ZT_TXM_OK(skb)) {
		int r;

		mutex_lock(&z->lock);
		r = zt_v_txe_add(z, skb);
		mutex_unlock(&z->lock);
		if (r) {
			z->tx_dropped++;
			zt_v_free(z, hw, skb);
		}
		return;
	}
	zt_tx_one_sync(z, hw, skb, legacy);
}

static void zt_tx_one_sync(struct zt_dev *z, struct ieee80211_hw *hw, struct sk_buff *skb,
			   bool legacy)
{
	int ret;

	mutex_lock(&z->lock);
	ret = zt_v_tx_skb(z, skb);
	mutex_unlock(&z->lock);
	if (ret) {
		z->tx_dropped++;
		zt_v_free(z, hw, skb);
		return;
	}
	zt_tx_report_status(z, hw, skb, legacy);
}

/*
 * Block ack requests.
 *
 * The MAC receives block acks into a second queue (0x26b081d8), which the firmware
 * keeps to itself. Nor is there a useful way to have it wait for the answer: set to
 * "ACK" (0x200) the MAC does not take a block ack for one, set to "compressed
 * block ack" (0x600) it repeats an unanswered request some 380 times. So send it
 * without waiting for an answer, look for the block ack in the queue, pass it up,
 * and repeat the request here.
 *
 * An entry is a receive header; +16 points to a payload descriptor whose +8 and
 * +12 are the first and last byte of the frame, FCS included. The next entry
 * follows the frame (0x610d7e50); less than 84 bytes before the end the queue
 * starts over (0x610d7db4).
 */
#define ZT_REPLY_START	0x210730a0
#define ZT_REPLY_END	0x21073390
#define ZT_REPLY_WPTR	0x26b081e4	/* bit 31 toggles on each lap */
#define ZT_REPLY_HDR	84
#define ZT_REPLY_MAGIC	0xbaadf00d
#define ZT_BAR_TRIES	3
#define ZT_BAR_WAIT	15		/* ms, for each try */

static bool zt_reply_addr(u32 a, u32 n)
{
	return a >= ZT_REPLY_START && a <= ZT_REPLY_END - n && !(a & 3);
}

/* z->lock held. Look through the entries from *pos to the write pointer */
static bool zt_bar_reply(struct zt_dev *z, const u8 *bar, u32 *pos)
{
	u8 b[8 + 48 + 28] = "WLAN", v[16], *ba = b + 56;
	u32 w, desc, first, last;
	int i;

	if (zt_reg_read(z, ZT_REPLY_WPTR, &w))
		return false;
	w &= ~BIT(31);
	for (i = 0; i < 4 && *pos != w; i++) {
		if (ZT_REPLY_END - *pos < ZT_REPLY_HDR)
			*pos = ZT_REPLY_START;
		if (!zt_reply_addr(*pos, ZT_REPLY_HDR) || zt_v_mem_read(z, *pos + 8, v, 12) ||
		    get_unaligned_le32(v) != ZT_REPLY_MAGIC)
			break;
		desc = get_unaligned_le32(v + 8);
		if (!zt_reply_addr(desc, 16) || zt_v_mem_read(z, desc + 8, v, 8))
			break;
		first = get_unaligned_le32(v);
		last = get_unaligned_le32(v + 4);
		if (!zt_reply_addr(first, 4) || last < first || last >= ZT_REPLY_END)
			break;
		if (last - first + 1 == 28 + FCS_LEN && !zt_v_mem_read(z, first, ba, 28) &&
		    (ba[0] & 0xfc) == 0x94 && ether_addr_equal_unaligned(ba + 4, bar + 10) &&
		    ether_addr_equal_unaligned(ba + 10, bar + 4)) {
			/* header +36 on is what the firmware uploads as descriptor */
			if (!zt_v_mem_read(z, *pos + 36, b + 8, 40) &&
			    READ_ONCE(z->mac_started)) {
				put_unaligned_le16(48 + 28, b + 4);
				put_unaligned_le16(T_RX_DATA0, b + 6);
				zt_rx_inject(z, b, sizeof(b));
			}
			return true;
		}
		*pos = (last & ~3) + 4;
	}
	*pos = w;
	return false;
}

static void zt_tx_bar(struct zt_dev *z, struct sk_buff *skb)
{
	struct zt_txmeta *m = ZT_TXM(skb);
	bool found = false;
	int try, ret = 0;
	u32 pos = 0;

	m->fl |= ZT_TXF_NOACK;
	for (try = 0; try < ZT_BAR_TRIES && !found && !ret; try++) {
		unsigned long end;

		mutex_lock(&z->lock);
		ret = zt_reg_read(z, ZT_REPLY_WPTR, &pos);
		pos &= ~BIT(31);
		if (!ret)
			ret = zt_v_tx_skb(z, skb);
		mutex_unlock(&z->lock);
		end = jiffies + msecs_to_jiffies(ZT_BAR_WAIT);
		while (!ret && !found && READ_ONCE(z->alive)) {
			bool over = time_after(jiffies, end);

			usleep_range(200, 400);
			mutex_lock(&z->lock);
			found = zt_bar_reply(z, skb->data, &pos);
			mutex_unlock(&z->lock);
			if (over)
				break;
		}
	}
	if (ret) {
		z->tx_dropped++;
		zt_v_free(z, z->hw, skb);
		return;
	}
	zt_v_status(z->hw, skb, found, false);
}

static void zt_tx_work(struct work_struct *w)
{
	struct zt_dev *z = container_of(w, struct zt_dev, tx_work);
	unsigned long flags;
	struct sk_buff *skb;
	u8 acs, ac;

	for (;;) {
		/* 1) frames queued by .tx */
		while ((skb = skb_dequeue(&z->txq))) {
			zt_inj_prepare(z, skb);
			if (ZT_TXM_OK(skb) && zt_is_bar(z, skb) &&
			    !(ZT_TXM(skb)->fl & ZT_TXF_NOACK)) {
				zt_v_txe_flush_l(z);	/* the frames it asks about */
				zt_tx_bar(z, skb);
				continue;
			}
			zt_tx_one(z, z->hw, skb, true);
		}

		/* 2) the TXQs woken since the last pass, each drained until empty */
		/*
		 * Only the ACs are noted, never the txq pointers: a station can be
		 * removed (and its txqs freed) between wake_tx_queue and this pass.
		 */
		spin_lock_irqsave(&z->txq_lock, flags);
		acs = z->txq_acs;
		z->txq_acs = 0;
		spin_unlock_irqrestore(&z->txq_lock, flags);
		zt_v_txe_flush_l(z);		/* comp queue drained */
		if (!acs)
			return;
		for (ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
			/*
			 * mac80211's scheduling loop: schedule_start(ac), next_txq(ac),
			 * tx_dequeue() until empty, return_txq(), ..., schedule_end(ac).
			 */
			int rounds = 0;

			if (!(acs & BIT(ac)))
				continue;

			ieee80211_txq_schedule_start(z->hw, ac);
			for (;;) {
				struct ieee80211_txq *txq = ieee80211_next_txq(z->hw, ac);
				bool sent_any = false;

				if (!txq)
					break;
				/* bounded: each round must send at least one frame */
				if (++rounds > ZT_TXQ_MAX_ROUNDS)
					break;
				for (;;) {
					/* process context: _ni variant; RCU only around dequeue */
					rcu_read_lock();
					skb = ieee80211_tx_dequeue_ni(z->hw, txq);
					rcu_read_unlock();
					if (!skb)
						break;
					zt_v_tx_meta(z, txq->sta, skb);
					sent_any = true;
					zt_tx_one(z, z->hw, skb, false);
				}

				ieee80211_return_txq(z->hw, txq, false);
				/* nothing sent: next_txq() would return the same queue forever */
				if (!sent_any)
					break;
			}
			ieee80211_txq_schedule_end(z->hw, ac);
		}
		zt_v_txe_flush_l(z);
	}
}

static void zt_mac_wake_tx_queue(struct ieee80211_hw *hw, struct ieee80211_txq *txq)
{
	struct zt_dev *z = zt_from_hw(hw);
	unsigned long flags;

	WRITE_ONCE(z->txq_wakes, z->txq_wakes + 1);
	spin_lock_irqsave(&z->txq_lock, flags);
	z->txq_acs |= BIT(txq->ac);
	spin_unlock_irqrestore(&z->txq_lock, flags);
	schedule_work(&z->tx_work);
}

/* channel changes from mac80211 go to the firmware, so auth / assoc use the right radio setup */
static int zt_mac_config(struct ieee80211_hw *hw, int radio_idx, u32 changed)
{
	struct zt_dev *z = zt_from_hw(hw);
	u16 freq;

	if (!READ_ONCE(z->alive))
		return 0;
	if (!(changed & IEEE80211_CONF_CHANGE_CHANNEL) || !hw->conf.chandef.chan)
		goto idle;
	freq = hw->conf.chandef.chan->center_freq;
	mutex_lock(&z->lock);
	/* vendor FUN_140001c20 -> FUN_140006510 -> (ztop) FUN_14001fa30: chandef */
	if (zt_set_chandef(z, &hw->conf.chandef))
		dev_warn(&z->intf->dev, "config: no CFM for channel %u MHz\n", freq);
	else
		dev_dbg(&z->intf->dev, "config: channel %u MHz width %d cf1 %u\n", freq,
			hw->conf.chandef.width, hw->conf.chandef.center_freq1);
	mutex_unlock(&z->lock);
idle:
	/* rwnx_ops_config (Windows FUN_140001c20): IEEE80211_CONF_CHANGE_IDLE ->
	 * rwnx_send_set_idle(conf.flags & IEEE80211_CONF_IDLE), after the channel.
	 */
	if (changed & IEEE80211_CONF_CHANGE_IDLE) {
		u8 v = !!(hw->conf.flags & IEEE80211_CONF_IDLE);

		mutex_lock(&z->lock);
		if (zt_cmd_fifo(z, 0x0022, &v, 1, 0x0023, 1000))
			dev_warn(&z->intf->dev, "MM_SET_IDLE(%u): no CFM\n", v);
		else
			dev_dbg(&z->intf->dev, "config: idle -> %u\n", v);
		mutex_unlock(&z->lock);
	}
	return 0;
}

/*
 * Kernel compatibility: mac80211 6.17 added an int radio_idx argument to
 * config, set_frag_threshold, set_rts_threshold, set_coverage_class,
 * set_antenna and get_antenna (include/net/mac80211.h, v6.16 vs v6.17).
 * The driver implements the 6.17 form and wraps it for 6.12-6.16, so the
 * 6.12 minimum in dkms.conf holds.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 17, 0)
static int zt_mac_config_compat(struct ieee80211_hw *hw, u32 changed)
{
	return zt_mac_config(hw, 0, changed);
}

#define ZT_MAC_CONFIG_OP	zt_mac_config_compat
#else
#define ZT_MAC_CONFIG_OP	zt_mac_config
#endif

/* .tx only queues; zt_tx_work() sends */
static void zt_mac_tx(struct ieee80211_hw *hw, struct ieee80211_tx_control *control,
		      struct sk_buff *skb)
{
	struct zt_dev *z = zt_from_hw(hw);

	if (!READ_ONCE(z->alive)) {
		z->tx_dropped++;
		ieee80211_free_txskb(hw, skb);
		return;
	}
	zt_v_tx_meta(z, control ? control->sta : NULL, skb);
	skb_queue_tail(&z->txq, skb);
	schedule_work(&z->tx_work);
}

static void zt_mac_configure_filter(struct ieee80211_hw *hw, unsigned int changed_flags,
				    unsigned int *total_flags, u64 multicast)
{
	struct zt_dev *z = zt_from_hw(hw);

	*total_flags &= ZT_SUPPORTED_FILTERS;
	mutex_lock(&z->lock);
	z->fif_last = *total_flags;
	z->rx_filter = zt_rx_filter(*total_flags) | ZT_RX_FILTER_OR(z);
	if (READ_ONCE(z->alive)) {
		if (zt_send_filter(z))
			dev_warn(&z->intf->dev, "MM_SET_FILTER %#010x: no CFM\n", z->rx_filter);
		else
			dev_dbg(&z->intf->dev, "rx filter fif=%#x -> %#010x\n",
				*total_flags, z->rx_filter);
	}
	mutex_unlock(&z->lock);
}

/* ------------------------------------------------------------------ scanning */

/*
 * mac80211 scans in software, as under Windows (rwnx_ops_sw_scan_start
 * FUN_1400029b0, _complete FUN_140002a10): it changes channel, sends the probe
 * requests and opens the RX filter. The firmware sends no beacons in between.
 */
static void zt_mac_sw_scan_start(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
				 const u8 *mac_addr)
{
	struct zt_dev *z = zt_from_hw(hw);
	u8 v = 1;

	mutex_lock(&z->lock);
	if (READ_ONCE(z->alive) && zt_cmd_fifo(z, 0x0104, &v, 1, 0x0105, 1000))
		dev_warn(&z->intf->dev, "scan start: no CFM\n");
	mutex_unlock(&z->lock);
}

static void zt_mac_sw_scan_complete(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	struct zt_dev *z = zt_from_hw(hw);
	u8 v = 0;

	mutex_lock(&z->lock);
	if (READ_ONCE(z->alive) && zt_cmd_fifo(z, 0x0104, &v, 1, 0x0105, 1000))
		dev_warn(&z->intf->dev, "scan end: no CFM\n");
	mutex_unlock(&z->lock);
}

/*
 * FUN_14001ee4c MM 0x28 { sta_idx; type 0 TX / 1 RX; tid; le16 bufsz; le16 ssn }
 * -> CFM { status }
 */
static int zt_v_ba_add(struct zt_dev *z, u8 sta, u8 type, u8 tid, u16 bufsz, u16 ssn, u8 *st)
{
	u8 b[7] = { sta, type, tid };

	put_unaligned_le16(bufsz, b + 3);
	put_unaligned_le16(ssn, b + 5);
	*st = 0xff;
	return zt_v_msg(z, 0x0028, b, 7, true, st, 1, NULL);
}

/* FUN_14001ef2c MM 0x2a { sta_idx; 0; tid } -> CFM { status: 2 DELETED, 3 DOESNT_EXIST } */
static int zt_v_ba_del(struct zt_dev *z, u8 sta, u8 tid, u8 *st)
{
	u8 b[3] = { sta, 0, tid };

	*st = 0xff;
	return zt_v_msg(z, 0x002a, b, 3, true, st, 1, NULL);
}

/*
 * rwnx_ops_ampdu_action, FUN_1400025e0. TX BA_ADD goes out at TX_OPERATIONAL with
 * the negotiated buf_size and the ssn kept from TX_START (which sends nothing);
 * RX_START registers the RX agreement (BA_ADD type 1) and always succeeds --
 * reordering is mac80211's (SUPPORTS_REORDERING_BUFFER not set); RX_STOP sends
 * nothing; TX stops send BA_DEL and call stop_tx_ba_cb for all but FLUSH.
 */
static int zt_v_mac_ampdu_action(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
				 struct ieee80211_ampdu_params *p)
{
	struct zt_dev *z = zt_from_hw(hw);
	struct zt_sta *zs = zt_sta(p->sta);
	u8 st = 0xff;	/* not set if the message fails */
	int ret = 0;

	if (!zs->valid)
		return -EINVAL;
	switch (p->action) {
	case IEEE80211_AMPDU_RX_START:
		mutex_lock(&z->lock);
		if (zt_v_ba_add(z, zs->sta_idx, 1, p->tid, p->buf_size, p->ssn, &st))
			dev_warn(&z->intf->dev, "ba_add rx: send failed\n");
		mutex_unlock(&z->lock);
		return 0;
	case IEEE80211_AMPDU_RX_STOP:
		return 0;
	case IEEE80211_AMPDU_TX_START:
		zs->ba_ssn[p->tid] = p->ssn;
		ieee80211_start_tx_ba_cb_irqsafe(vif, p->sta->addr, p->tid);
		return 0;
	case IEEE80211_AMPDU_TX_STOP_CONT:
	case IEEE80211_AMPDU_TX_STOP_FLUSH:
	case IEEE80211_AMPDU_TX_STOP_FLUSH_CONT:
		/*
		 * mac80211 does not let the driver refuse a stop (agg-tx.c: "HW shall
		 * not deny going back to legacy"), so a failed BA_DEL is only logged.
		 * After disconnect (!alive) the firmware is gone: skip the message.
		 */
		mutex_lock(&z->lock);
		if (READ_ONCE(z->alive) &&
		    (zt_v_ba_del(z, zs->sta_idx, p->tid, &st) || (st != 2 && st != 3)))
			dev_warn(&z->intf->dev, "ba_del tid %u: status %u\n", p->tid, st);
		mutex_unlock(&z->lock);
		clear_bit(p->tid, &zs->ba_tried);
		if (p->action != IEEE80211_AMPDU_TX_STOP_FLUSH)
			ieee80211_stop_tx_ba_cb_irqsafe(vif, p->sta->addr, p->tid);
		return 0;
	case IEEE80211_AMPDU_TX_OPERATIONAL:
		mutex_lock(&z->lock);
		ret = zt_v_ba_add(z, zs->sta_idx, 0, p->tid, p->buf_size, zs->ba_ssn[p->tid], &st);
		mutex_unlock(&z->lock);
		dev_dbg(&z->intf->dev, "ba_add tx: sta %u tid %u bufsz %u ssn %u -> %u\n",
			zs->sta_idx, p->tid, p->buf_size, zs->ba_ssn[p->tid], st);
		return (ret || st) ? -EIO : 0;
	default:
		return -EOPNOTSUPP;
	}
}

/* ================================================================== vendor control
 *
 * The ztop branch of the vendor's rwnx_send_* (usbwifi_ndis650.sys msg-ops table
 * 0x1400db770), one function per message, same packed layouts and IDs.  The
 * mac80211 ops below are the vendor's rwnx_ops_* (ops table 0x1400eb010).
 */

/* FUN_14001eaec(dev, nonblock, msg, ..., wait, resp, rlen): CFM = id + 1 */
static int zt_v_msg(struct zt_dev *z, u16 id, const void *b, u16 len, bool wait,
		    u8 *resp, u16 rmax, u16 *rlen)
{
	u8 tmp[64];
	u16 rl = 0;
	int ret;

	ret = zt_cmd_fifo_resp(z, id, b, len, wait ? id + 1 : -1, 1000, tmp, sizeof(tmp),
			       &rl);
	if (ret) {
		/* after unplug every teardown message fails; only a live device warns */
		if (READ_ONCE(z->alive))
			dev_warn(&z->intf->dev, "vmsg %#06x: %s\n", id,
				 ret == -ETIMEDOUT ? "no CFM" : "send failed");
		return ret;
	}
	if (resp)
		memcpy(resp, tmp, min(rl, rmax));
	if (rlen)
		*rlen = rl;
	return 0;
}

/* FUN_14001ffec MM 0x1e { u8 vif; u8 active; u16 aid } */
static int zt_v_set_vif_state(struct zt_dev *z, u8 vif, bool active, u16 aid)
{
	u8 b[4] = { vif, active };

	put_unaligned_le16(aid, b + 2);
	return zt_v_msg(z, 0x001e, b, 4, true, NULL, 0, NULL);
}

/* FUN_14001f988 MM 0x18 { u8 vif; u8 bssid[6] } */
static int zt_v_set_bssid(struct zt_dev *z, u8 vif, const u8 *bssid)
{
	u8 b[7] = { vif };

	memcpy(b + 1, bssid, ETH_ALEN);
	return zt_v_msg(z, 0x0018, b, 7, true, NULL, 0, NULL);
}

/* FUN_14001f778 MM 0x14 { u8 vif; u16 beacon_int } */
static int zt_v_set_beacon_int(struct zt_dev *z, u8 vif, u16 bi)
{
	u8 b[3] = { vif };

	put_unaligned_le16(bi, b + 1);
	return zt_v_msg(z, 0x0014, b, 3, true, NULL, 0, NULL);
}

/* FUN_14001fae4 MM 0x12 { u8 dtim_period } */
static int zt_v_dtim(struct zt_dev *z, u8 period)
{
	return zt_v_msg(z, 0x0012, &period, 1, true, NULL, 0, NULL);
}

/* FUN_14001f814 MM 0x16 { u8 vif; u8 band; u32 rates } */
static int zt_v_set_br(struct zt_dev *z, u8 vif, u8 band, u32 rates)
{
	u8 b[6] = { vif, band };

	put_unaligned_le32(rates, b + 2);
	return zt_v_msg(z, 0x0016, b, 6, true, NULL, 0, NULL);
}

/* FUN_14001fed0 MM 0x20 { u8 slot_us } : 9 short, 20 long */
static int zt_v_slottime(struct zt_dev *z, bool short_slot)
{
	u8 v = short_slot ? 9 : 20;

	return zt_v_msg(z, 0x0020, &v, 1, true, NULL, 0, NULL);
}

/* FUN_14001fcc4 MM 0x2c { u8 vif; s8 power } -> CFM { u8, u8 } */
static int zt_v_set_power(struct zt_dev *z, struct zt_vif *zv, s8 power)
{
	u8 b[2] = { zv->vif_idx, (u8)power }, r[2] = { 0 };
	u16 rl = 0;
	int ret = zt_v_msg(z, 0x002c, b, 2, true, r, 2, &rl);

	if (!ret) {
		zv->txpower_idx = r[0];	/* fw 0x610dfa02: cfm {u8 hw_pwr_idx; s8 dBm} */
		zv->txpower = r[1];
		zv->txpower_ok = rl >= 2;
	}
	return ret;
}

/* the power the firmware set, which can be below the one asked for */
static int zt_v_mac_get_txpower(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 14, 0)
				unsigned int link_id,
#endif
				int *dbm)
{
	struct zt_vif *zv = zt_vif(vif);

	*dbm = READ_ONCE(zv->txpower_ok) ? (s8)READ_ONCE(zv->txpower) : vif->bss_conf.txpower;
	return *dbm == INT_MIN ? -EINVAL : 0;
}

/* FUN_14001f0b0 MM 0x4c { u8 vif; s8 thold; u8 hyst } */
static int zt_v_cfg_rssi(struct zt_dev *z, u8 vif, s32 thold, u32 hyst)
{
	u8 b[3] = { vif, (u8)thold, (u8)hyst };

	return zt_v_msg(z, 0x004c, b, 3, true, NULL, 0, NULL);
}

/* FUN_14001f8c0 MM 0x5a { u8 vif; u8 color & 0x3f; u8 enabled | partial << 1; 2 x 0 } */
static int zt_v_bss_color(struct zt_dev *z, u8 vif, u8 color, bool enabled, bool partial)
{
	u8 b[5] = { vif, color & 0x3f, (enabled ? 1 : 0) | (partial ? 2 : 0) };

	dev_dbg(&z->intf->dev, "bss_color: vif %u color %u en %d partial %d\n",
		vif, color & 0x3f, enabled, partial);

	return zt_v_msg(z, 0x005a, b, 5, true, NULL, 0, NULL);
}

/* FUN_14002021c MM 0x106 { u8 vif; u8 sta_idx; u8 changed; u8 bw; u8 nss; 0 }; the CFM 0x0107 is empty.
 * The vendor driver has the sender (rwnx_send_sta_rc_update) but never calls it, so the
 * encoding follows the firmware handler (0x610d99e2 -> 0x610e833e):
 *   changed bit 0 (IEEE80211_RC_BW_CHANGED): bw is read, else "unchanged";
 *   changed bit 3 (IEEE80211_RC_NSS_CHANGED): nss is read, else "unchanged";
 *   bw 0/1/2 = 20/40/80 MHz, larger values are ignored (keeps the current width);
 *   nss is zero-based (0 = 1 stream, 1 = 2 streams), larger values are ignored.
 */
static int zt_v_sta_rc_update(struct zt_dev *z, u8 vif, u8 sta_idx, u8 changed, u8 bw,
			      u8 nss)
{
	u8 b[6] = { vif, sta_idx, changed & (ZT_RC_BW | ZT_RC_NSS), min_t(u8, bw, 2),
		    min_t(u8, nss, 1), 0 };

	return zt_v_msg(z, 0x0106, b, 6, true, NULL, 0, NULL);
}

/* FUN_14001fb6c MM 0x1a { u8 vif; u8 ac; u8 uapsd; u32 edca } - the vendor sends its own
 * per-AC words (rwnx_mod_params edca_bk/be/vi/vo, .data 0x1400eb3fc), not mac80211's
 */
static const u32 zt_v_edca[4] = { 0x00000217, 0x00000213, 0x0005e212, 0x0002f211 };

static int zt_v_set_edca(struct zt_dev *z, u8 vif, u8 ac, bool uapsd)
{
	u8 b[7] = { vif, ac, uapsd };

	put_unaligned_le32(ac < 4 ? zt_v_edca[ac] : 0x213, b + 3);
	return zt_v_msg(z, 0x001a, b, 7, true, NULL, 0, NULL);
}

/* FUN_14001fc2c MM 0x54 { u32 rec[4] } (HE MU EDCA, mac80211 queue order) */
static int zt_v_set_mu_edca(struct zt_dev *z, const u32 *rec)
{
	u8 b[16];
	int i;

	for (i = 0; i < 4; i++)
		put_unaligned_le32(rec[i], b + 4 * i);
	return zt_v_msg(z, 0x0054, b, 16, true, NULL, 0, NULL);
}

/* FUN_140020194 MM 0x0c { u8 sta_idx } */
static int zt_v_sta_del(struct zt_dev *z, u8 sta_idx)
{
	return zt_v_msg(z, 0x000c, &sta_idx, 1, true, NULL, 0, NULL);
}

/* FUN_14001f5b0 MM 0x26 { u8 hw_key_idx } */
static int zt_v_key_del(struct zt_dev *z, u8 hw_key_idx)
{
	return zt_v_msg(z, 0x0026, &hw_key_idx, 1, true, NULL, 0, NULL);
}

/* FUN_14001f44c MM 0x24 { vif; sta_idx; key_idx (group only); len; key[32]; cipher;
 * spp 0; pairwise } -> CFM { status; hw_key_idx }
 */
static int zt_v_key_add(struct zt_dev *z, u8 vif, u8 sta_idx, bool pairwise,
			const u8 *key, u8 klen, u8 key_idx, u8 cipher, u8 *cfm)
{
	u8 b[0x27];
	u16 rl = 0;

	memset(b, 0, sizeof(b));
	b[0] = vif;
	b[1] = sta_idx;
	if (sta_idx == 0xff)
		b[2] = key_idx;
	b[3] = klen;
	memcpy(b + 4, key, min_t(u8, klen, 32));
	b[0x24] = cipher;
	b[0x25] = 0;
	b[0x26] = pairwise;
	cfm[0] = 0xff;
	return zt_v_msg(z, 0x0024, b, sizeof(b), true, cfm, 2, &rl);
}

/*
 * STA_ADD body, FUN_140023058 (ztop_fill_sta_req_info) + FUN_140023580:
 * a 0x14-byte rate-control block then mm_sta_add_req without the TDLS fields.
 */
static u8 zt_v_ridx_max(u16 m)		/* FUN_1400234c4 */
{
	int i;

	if (!m)
		return 12;
	for (i = 11; i >= 0; i--)
		if (m & BIT(i))
			return i;
	return 12;
}

static u16 zt_v_mcs_and(u16 peer, u16 own)	/* FUN_1400234f8 */
{
	u16 r = 0xffff;
	int i;

	for (i = 0; i < 8; i++) {
		u8 a = (peer >> (2 * i)) & 3, b = (own >> (2 * i)) & 3;

		if (a == 3 || b == 3)
			break;
		r = (r & ~(3 << (2 * i))) | (min(a, b) << (2 * i));
	}
	return r;
}

static void zt_v_sta_body(struct zt_dev *z, struct ieee80211_vif *vif,
			  struct ieee80211_sta *sta, u8 *p)
{
	struct ieee80211_link_sta *ls = &sta->deflink;
	const struct ieee80211_sta_ht_cap *ht = &ls->ht_cap;
	const struct ieee80211_sta_vht_cap *vht = &ls->vht_cap;
	const struct ieee80211_sta_he_cap *he = &ls->he_cap;
	struct ieee80211_supported_band *sb;
	struct ieee80211_channel *ch = z->hw->conf.chandef.chan;
	u8 band = ch ? ch->band : NL80211_BAND_2GHZ;
	u32 flags = 0, amp_he = 0, amp_vht = 0;
	u16 amp_ht = 0, lmap;
	u8 spacing = 0, bw, i;

	memset(p, 0, 0x30);
	sb = z->hw->wiphy->bands[band];

	/* ztop_fill_sta_req_info */
	if (ht->ht_supported) {
		static const u8 dens[8] = { 0, 1, 1, 1, 2, 4, 8, 0x10 };
		u8 nss_own = 2;

		flags |= BIT(1);			/* STA_HT_CAPA */
		amp_ht = (1 << (13 + ht->ampdu_factor)) - 1;
		spacing = dens[ht->ampdu_density & 7];
		/* own tx streams from tx_params: TX_DEFINED, !RX_DIFF -> highest rx_mask byte */
		if (sb && (sb->ht_cap.mcs.tx_params & IEEE80211_HT_MCS_TX_DEFINED)) {
			if (sb->ht_cap.mcs.tx_params & IEEE80211_HT_MCS_TX_RX_DIFF) {
				nss_own = ((sb->ht_cap.mcs.tx_params >> 2) & 3) + 1;
			} else {
				for (nss_own = 3; nss_own && !sb->ht_cap.mcs.rx_mask[nss_own]; nss_own--)
					;
				nss_own++;
			}
		} else {
			nss_own = 4;
		}
		for (i = 0; i < nss_own && i < 4; i++)
			p[4 + i] = ht->mcs.rx_mask[i];	/* effective HT map, struct+0x52 */
		amp_vht = amp_ht;
		if (vht->vht_supported) {
			u8 e = (vht->cap >> 23) & 7;

			flags |= BIT(2);		/* STA_VHT_CAPA */
			amp_vht = (1 << (13 + e)) - 1;
		}
		amp_he = amp_vht;
		if (he->has_he) {
			u8 ext = (he->he_cap_elem.mac_cap_info[3] >> 3) & 3;

			flags |= BIT(5);		/* STA_HE_CAPA */
			if (!vht->vht_supported) {
				if (ht->ampdu_factor == 3 && ext)
					amp_he = (1 << (16 + ext)) - 1;
				else
					amp_he = amp_ht;
			} else if (((vht->cap >> 23) & 7) == 7 && ext) {
				amp_he = (1 << (20 + ext)) - 1;
			}
		}
	}

	/* FUN_140023580: rate-control block */
	lmap = (u16)ls->supp_rates[band];
	if (band == NL80211_BAND_5GHZ)
		lmap <<= 4;
	for (i = 0; i < 12 && !(lmap & BIT(i)); i++)
		;
	p[2] = i;				/* r_idx_min */
	p[3] = zt_v_ridx_max(lmap);		/* r_idx_max */
	put_unaligned_le16(lmap, p + 8);	/* rate_map_l */
	bw = ls->bandwidth;
	p[10] = bw;				/* bw_max */
	if (ht->ht_supported) {
		bool sgi = false;

		if (!he->has_he) {
			if (!vht->vht_supported) {
				u32 m;

				p[0] = 2;		/* HT */
				for (i = 3; i && !p[4 + i]; i--)
					;
				p[11] = i;		/* no_ss */
				m = get_unaligned_le32(p + 4);
				for (i = 0; i < 32 && (m & BIT(i)); i++)
					;
				p[1] = i - 1;		/* mcs_max */
				if (ht->cap & IEEE80211_HT_CAP_LDPC_CODING)
					p[0x13] = 1;
			} else {
				u16 m = zt_v_mcs_and(le16_to_cpu(vht->vht_mcs.rx_mcs_map),
						     sb ? le16_to_cpu(sb->vht_cap.vht_mcs.tx_mcs_map) : 0xffff);
				p[0] = 4;		/* VHT */
				put_unaligned_le16(m, p + 4);
				for (i = 7; i && ((m >> (2 * i)) & 3) == 3; i--)
					;
				p[11] = i;
				p[1] = (m & 3) == 1 ? 8 : (m & 3) == 2 ? 9 : 7;
				if (vht->cap & IEEE80211_VHT_CAP_RXLDPC)
					p[0x13] = 1;
			}
		} else {
			const u8 *phy = he->he_cap_elem.phy_cap_info;
			u16 own = 0xffff, m;
			int k;

			if (sb)
				for (k = 0; k < sb->n_iftype_data; k++)
					if (sb->iftype_data[k].types_mask & BIT(vif->type))
						own = le16_to_cpu(sb->iftype_data[k].he_cap.he_mcs_nss_supp.tx_mcs_80);
			m = zt_v_mcs_and(le16_to_cpu(he->he_mcs_nss_supp.rx_mcs_80), own);
			p[0] = 5;			/* HE */
			put_unaligned_le16(m, p + 4);
			for (i = 7; i && ((m >> (2 * i)) & 3) == 3; i--)
				;
			p[11] = i;
			p[1] = (m & 3) == 1 ? 9 : (m & 3) == 2 ? 11 : 7;
			if (phy[1] & 0x20)
				p[0x13] = 1;		/* LDPC in payload */
			p[0x0e] = 1;			/* dcm */
			switch (phy[3] & 0x18) {
			case 0x00:
				p[0x0e] = 0;
				break;
			case 0x08:
				p[0x0f] = 0;
				break;
			case 0x10:
				p[0x0f] = 1;
				break;
			case 0x18:
				p[0x0f] = 4;
				break;
			}
			if (phy[3] & 0x18) {
				p[0x10] = (phy[3] & 0x24) == 0x24;
				p[0x11] = (phy[8] & 0xc0) >> 6;
			}
			p[0x12] = (phy[6] >> 5) & 1;	/* he_er_106 */
		}
		if (bw == 0)
			sgi = ht->cap & IEEE80211_HT_CAP_SGI_20;
		else if (bw == 1)
			sgi = ht->cap & IEEE80211_HT_CAP_SGI_40;
		else if (bw == 2)
			sgi = vht->cap & IEEE80211_VHT_CAP_SHORT_GI_80;
		if (sgi)
			p[0x0c] = 1;
	}

	/* mm_sta_add_req */
	put_unaligned_le32(flags, p + 0x14);
	put_unaligned_le32(amp_he, p + 0x18);
	put_unaligned_le32(amp_vht, p + 0x1c);
	put_unaligned_le32(0, p + 0x20);		/* paid_gid */
	put_unaligned_le16(amp_ht, p + 0x24);
	memcpy(p + 0x26, sta->addr, ETH_ALEN);
	p[0x2c] = spacing;
	p[0x2d] = zt_vif(vif)->vif_idx;
	p[0x2e] = vif->bss_conf.bssid_index;
	p[0x2f] = vif->bss_conf.bssid_indicator;
}

/* rwnx_ops_sta_add (FUN_140001710) -> ztop_msg_sta_add_new (FUN_14002009c) */
static int zt_v_mac_sta_add(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			    struct ieee80211_sta *sta)
{
	struct zt_dev *z = zt_from_hw(hw);
	struct zt_sta *zs = zt_sta(sta);
	u8 body[0x30], r[3] = { 0, 0, 0xff };
	u16 rl = 0;
	int ret;

	zt_v_sta_body(z, vif, sta, body);
	dev_dbg(&z->intf->dev, "sta_add %pM aid %u: %*ph\n", sta->addr, sta->aid, 0x30, body);
	mutex_lock(&z->lock);
	ret = zt_v_msg(z, 0x000a, body, sizeof(body), true, r, 3, &rl);
	mutex_unlock(&z->lock);
	if (ret)
		return ret;
	if (r[2]) {		/* CFM { sta_idx, hw_sta_idx, status } */
		dev_warn(&z->intf->dev, "sta_add: status %u\n", r[2]);
		return -EIO;
	}
	zs->sta_idx = r[0];
	zs->hw_sta_idx = r[1];
	zs->vif_idx = zt_vif(vif)->vif_idx;
	/* FUN_140001710: VHT partial AID / group id */
	zs->paid_gid = 0x3f;
	if (sta->deflink.vht_cap.vht_supported) {
		u16 paid = 0, gid = 0;

		if (vif->type == NL80211_IFTYPE_AP) {
			paid = (sta->aid + ((vif->addr[5] >> 4 ^ vif->addr[5]) & 0xf) * 32) & 0x1ff;
			gid = 63;
		} else if (vif->type == NL80211_IFTYPE_STATION ||
			   vif->type == NL80211_IFTYPE_MESH_POINT) {
			paid = ((sta->addr[4] >> 7) | (sta->addr[5] << 1)) & 0x1ff;
			gid = 0;
		}
		zs->paid_gid = (paid << 6) | gid;
	}
	zs->valid = true;
	/* the community TX path keys off z->sta_idx for the station's AP */
	if (vif->type == NL80211_IFTYPE_STATION) {
		z->sta_idx = r[0];
		z->sta_valid = true;
	}
	dev_dbg(&z->intf->dev, "sta_add: sta_idx %u hw_sta_idx %u\n", r[0], r[1]);
	return 0;
}

/* rwnx_ops_sta_remove (FUN_1400019d0) -> MM 0x0c */
static int zt_v_mac_sta_remove(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			       struct ieee80211_sta *sta)
{
	struct zt_dev *z = zt_from_hw(hw);
	struct zt_sta *zs = zt_sta(sta);
	int ret = 0;

	if (!zs->valid)
		return 0;
	mutex_lock(&z->lock);
	ret = zt_v_sta_del(z, zs->sta_idx);
	mutex_unlock(&z->lock);
	zs->valid = false;
	if (vif->type == NL80211_IFTYPE_STATION && z->sta_idx == zs->sta_idx)
		z->sta_valid = false;
	return ret;
}

/* rwnx_ops_set_tim (FUN_1400037f0) -> MM 0x42 { vif; u16 aid; set }, non-blocking.
 * mac80211 may call set_tim in atomic context, so the message goes from a work.
 */
static void zt_v_tim_work(struct work_struct *w)
{
	struct zt_dev *z = container_of(w, struct zt_dev, tim_work);
	struct zt_tim_req t;
	unsigned long fl;
	u8 b[4];

	for (;;) {
		spin_lock_irqsave(&z->tim_lock, fl);
		if (z->tim_head == z->tim_tail) {
			spin_unlock_irqrestore(&z->tim_lock, fl);
			return;
		}
		t = z->tim_q[z->tim_tail++ % ARRAY_SIZE(z->tim_q)];
		spin_unlock_irqrestore(&z->tim_lock, fl);
		b[0] = t.vif;
		put_unaligned_le16(t.aid, b + 1);
		b[3] = t.set;
		mutex_lock(&z->lock);
		/* mac80211 puts the TIM into a beacon the host sends */
		if (READ_ONCE(z->alive) && t.vif == z->fw_bcn_vif)
			zt_v_msg(z, 0x0042, b, 4, false, NULL, 0, NULL);
		mutex_unlock(&z->lock);
	}
}

static int zt_v_mac_set_tim(struct ieee80211_hw *hw, struct ieee80211_sta *sta, bool set)
{
	struct zt_dev *z = zt_from_hw(hw);
	struct zt_tim_req t = { .vif = zt_sta(sta)->vif_idx, .set = set, .aid = sta->aid };
	unsigned long fl;

	WRITE_ONCE(zt_sta(sta)->tim, set);
	spin_lock_irqsave(&z->tim_lock, fl);
	if ((u8)(z->tim_head - z->tim_tail) < ARRAY_SIZE(z->tim_q))
		z->tim_q[z->tim_head++ % ARRAY_SIZE(z->tim_q)] = t;
	spin_unlock_irqrestore(&z->tim_lock, fl);
	schedule_work(&z->tim_work);
	return 0;
}

/* rwnx_ops_conf_tx (FUN_1400015a0): queue -> AC {3,2,1,0}; MU EDCA on queue 3 */
static int zt_v_mac_conf_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			    unsigned int link_id, u16 queue,
			    const struct ieee80211_tx_queue_params *params)
{
	static const u8 q2ac[4] = { 3, 2, 1, 0 };	/* .data 0x1400d9f00 */
	struct zt_dev *z = zt_from_hw(hw);
	struct zt_vif *zv = zt_vif(vif);
	int ret = 0;

	if (queue >= 4)
		return 0;
	zv->txq[queue] = *params;
	mutex_lock(&z->lock);
	if (queue == 3 && zv->txq[3].mu_edca) {
		u32 rec[4];
		int i;

		for (i = 0; i < 4; i++) {
			const struct ieee80211_he_mu_edca_param_ac_rec *r =
				&zv->txq[i].mu_edca_param_rec;

			rec[i] = r->aifsn | (r->ecw_min_max << 8) | (r->mu_edca_timer << 16);
		}
		ret = zt_v_set_mu_edca(z, rec);
	}
	if (!ret)
		ret = zt_v_set_edca(z, zv->vif_idx, q2ac[queue], params->uapsd);
	mutex_unlock(&z->lock);
	return ret ? -EIO : 0;
}

/* rwnx_ops_set_key (FUN_1400021c0) */
static int zt_v_mac_set_key(struct ieee80211_hw *hw, enum set_key_cmd cmd,
			    struct ieee80211_vif *vif, struct ieee80211_sta *sta,
			    struct ieee80211_key_conf *key)
{
	struct zt_dev *z = zt_from_hw(hw);
	u8 cipher, cfm[2];
	int ret;

	switch (key->cipher) {
	case WLAN_CIPHER_SUITE_WEP40:
		cipher = 0;
		break;
	case WLAN_CIPHER_SUITE_TKIP:
		cipher = 1;
		break;
	case WLAN_CIPHER_SUITE_CCMP:
		cipher = 2;
		break;
	case WLAN_CIPHER_SUITE_WEP104:
		cipher = 3;
		break;
	/* fw KEY_ADD codes (re-fw-mm.md); 4 = SMS4 is a fatal fw assert, 5 = BIP is
	 * refused: both stay in mac80211 software
	 */
	case WLAN_CIPHER_SUITE_GCMP:
		cipher = 6;
		break;
	case WLAN_CIPHER_SUITE_GCMP_256:
		cipher = 7;
		break;
	case WLAN_CIPHER_SUITE_CCMP_256:
		cipher = 8;
		break;
	default:
		return -EOPNOTSUPP;
	}
	/* fatal fw asserts: key index > 3, key > 32 bytes, pairwise sta index > 9 */
	if (key->keyidx > 3 || key->keylen > 32 || (sta && zt_sta(sta)->sta_idx > 9))
		return -EOPNOTSUPP;
	/* FUN_14001c744: device caps +0x15 == 1 (this dongle) keeps WEP/TKIP off the
	 * firmware; the vendor returns 0 there, which in Linux would claim hardware
	 * crypto that is not done, so hand them to mac80211 instead.
	 */
	if (cipher < 4 && cipher != 2)
		return -EOPNOTSUPP;
	if ((cipher >= 6 && !hw_gcmp) || (READ_ONCE(z->no_cipher) & BIT(cipher)))
		return -EOPNOTSUPP;

	if (cmd == DISABLE_KEY) {
		mutex_lock(&z->lock);
		zt_v_key_del(z, key->hw_key_idx);
		mutex_unlock(&z->lock);
		return 0;
	}
	mutex_lock(&z->lock);
	ret = zt_v_key_add(z, zt_vif(vif)->vif_idx,
			   sta ? zt_sta(sta)->sta_idx : 0xff,
			   !!(key->flags & IEEE80211_KEY_FLAG_PAIRWISE),
			   key->key, key->keylen, key->keyidx, cipher, cfm);
	mutex_unlock(&z->lock);
	if (ret)
		return -EIO;
	if (cfm[0]) {
		/* status 1 = cipher not in this MAC's feature bits (0x26b00004);
		 * nothing installed, so mac80211 does it in software
		 */
		dev_dbg(&z->intf->dev, "key_add: cipher %u status %u, software crypto\n",
			cipher, cfm[0]);
		if (cfm[0] == 1)	/* a chip property: do not ask again */
			WRITE_ONCE(z->no_cipher, z->no_cipher | BIT(cipher));
		return -EOPNOTSUPP;
	}
	key->hw_key_idx = cfm[1];
	key->flags |= IEEE80211_KEY_FLAG_GENERATE_IV;
	/*
	 * PMF (802.11w). The firmware has no BIP engine (KEY_ADD code 5 is refused,
	 * 0x610d9eaa), so mac80211 signs group-addressed management frames in
	 * software. Unicast robust management frames: the firmware's TX policy fill
	 * (0x610ed16a) uses the pairwise key for any frame with the Protected bit,
	 * which the vendor driver relies on. Here mac80211 encrypts them in software
	 * (SW_MGMT_TX), the path WPA3 was tested on. The hardware path also worked
	 * in testing, but management frames are too rare for it to matter.
	 */
	if (key->flags & IEEE80211_KEY_FLAG_PAIRWISE)
		key->flags |= IEEE80211_KEY_FLAG_SW_MGMT_TX;
	dev_dbg(&z->intf->dev, "key_add: %s idx %u cipher %u sta %d -> hw %u\n",
		sta ? "pairwise" : "group", key->keyidx, cipher,
		sta ? zt_sta(sta)->sta_idx : -1, cfm[1]);
	return 0;
}

struct zt_v_stas {
	struct ieee80211_vif *vif;
	int n;
	u8 idx[32];
};

static void zt_v_collect_sta(void *data, struct ieee80211_sta *sta)
{
	struct zt_v_stas *c = data;
	struct zt_sta *zs = zt_sta(sta);

	if (zs->valid && zs->vif_idx == zt_vif(c->vif)->vif_idx && c->n < ARRAY_SIZE(c->idx))
		c->idx[c->n++] = zs->sta_idx;
}

/* rwnx_ops_bss_info_changed (FUN_140001d60) */
static void zt_v_bss_info_changed(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
				  struct ieee80211_bss_conf *info, u64 changed)
{
	struct zt_dev *z = zt_from_hw(hw);
	struct zt_vif *zv = zt_vif(vif);
	bool renew = false;
	u8 v = zv->vif_idx;

	dev_dbg(&z->intf->dev, "bss_info: changed=%#llx vif %u type %d\n",
		changed, v, vif->type);
	mutex_lock(&z->lock);
	if (changed & BSS_CHANGED_ASSOC) {
		if (zt_v_set_vif_state(z, v, vif->cfg.assoc, vif->cfg.aid))
			goto out;
		/* set_ps_options only if mod_params +0x3c (off in this build) */
	}
	if (changed & BSS_CHANGED_BSSID)
		if (zt_v_set_bssid(z, v, info->bssid))
			goto out;
	if (changed & BSS_CHANGED_BEACON_INT) {
		if (zt_v_set_beacon_int(z, v, info->beacon_int))
			goto out;
		if (vif->type == NL80211_IFTYPE_AP || vif->type == NL80211_IFTYPE_MESH_POINT)
			if (zt_v_dtim(z, info->dtim_period))
				goto out;
	}
	if (changed & BSS_CHANGED_BEACON_ENABLED) {
		if (zt_v_set_vif_state(z, v, info->enable_beacon, 0))
			goto out;
		if (info->enable_beacon && fw_bcn) {
			u8 b = 0;

			/* fw beacons need MM not idle and SCAN_STATE 0 (mm_tbtt_evt) */
			zt_cmd_fifo(z, 0x0022, &b, 1, 0x0023, 1000);
			zt_cmd_fifo(z, 0x0104, &b, 1, 0x0105, 1000);
		}
		if (info->enable_beacon) {
			z->bcn_int = info->beacon_int;
			if (fw_bcn && z->fw_bcn_vif == 0xff)
				WRITE_ONCE(z->fw_bcn_vif, v);
			else
				WRITE_ONCE(z->bcn_vif, vif);
			set_bit(v, &z->bcn_map);
		} else {
			renew = zt_v_bcn_stop(z, vif);
		}
		zt_v_bcn_arm(z, READ_ONCE(z->bcn_map));
	}
	mutex_unlock(&z->lock);
	if (renew)
		zt_v_fw_bcn_renew(z);
	/* mod_params +0x8b; the host-sent one is built anew each time */
	if ((changed & BSS_CHANGED_BEACON) && vif != READ_ONCE(z->bcn_vif))
		zt_v_tx_beacon(z, vif);
	mutex_lock(&z->lock);
	if (changed & BSS_CHANGED_BASIC_RATES) {
		struct ieee80211_channel *ch = info->chanreq.oper.chan;

		if (ch) {
			struct ieee80211_supported_band *sb = hw->wiphy->bands[ch->band];

			if (zt_v_set_br(z, v, ch->band, info->basic_rates << sb->bitrates[0].hw_value))
				goto out;
		}
	}
	if (changed & BSS_CHANGED_ERP_SLOT)
		if (zt_v_slottime(z, info->use_short_slot))
			goto out;
	if (changed & BSS_CHANGED_TXPOWER)
		if (zt_v_set_power(z, zv, info->txpower))
			goto out;
	if (changed & BSS_CHANGED_BANDWIDTH) {
		static const u8 bw2chnl[] = {
			[NL80211_CHAN_WIDTH_20_NOHT] = 0, [NL80211_CHAN_WIDTH_20] = 0,
			[NL80211_CHAN_WIDTH_40] = 1, [NL80211_CHAN_WIDTH_80] = 2,
			[NL80211_CHAN_WIDTH_80P80] = 4, [NL80211_CHAN_WIDTH_160] = 3,
		};
		struct zt_v_stas c = { .vif = vif };
		u8 bw = info->chanreq.oper.width < ARRAY_SIZE(bw2chnl) ?
			bw2chnl[info->chanreq.oper.width] : 0;
		int i;

		/* vendor walks the vif's sta list (vif+0x340) */
		ieee80211_iterate_stations_atomic(hw, zt_v_collect_sta, &c);
		for (i = 0; i < c.n; i++)
			zt_v_sta_rc_update(z, v, c.idx[i], ZT_RC_BW, bw, 0);
	}
	/* fatal firmware assert on a non-STA vif (CFG_RSSI handler) */
	if ((changed & BSS_CHANGED_CQM) && vif->type == NL80211_IFTYPE_STATION)
		if (zt_v_cfg_rssi(z, v, info->cqm_rssi_thold, info->cqm_rssi_hyst))
			goto out;
	/* mac80211 fills he_bss_color at assoc / AP start without raising
	 * BSS_CHANGED_HE_BSS_COLOR (measured: never seen), so apply it there too;
	 * otherwise MAC reg 0x26b00034 stays 0 (colour unset)
	 */
	if ((changed & BSS_CHANGED_HE_BSS_COLOR) ||
	    (info->he_support && (((changed & BSS_CHANGED_ASSOC) && vif->cfg.assoc) ||
				  ((changed & BSS_CHANGED_BEACON_ENABLED) && info->enable_beacon))))
		zt_v_bss_color(z, v, info->he_bss_color.color, info->he_bss_color.enabled,
			       info->he_bss_color.partial);
out:
	mutex_unlock(&z->lock);
}

static enum hrtimer_restart zt_v_bcn_timer(struct hrtimer *t)
{
	struct zt_dev *z = container_of(t, struct zt_dev, bcn_timer);
	unsigned int tu = z->bcn_int ? z->bcn_int : 100;

	if (!READ_ONCE(z->bcn_map) || !READ_ONCE(z->alive))
		return HRTIMER_NORESTART;
	schedule_work(&z->bcn_work);
	hrtimer_forward_now(t, ns_to_ktime((u64)tu * 1024 * 1000));
	return HRTIMER_RESTART;
}

static void zt_v_bcn_arm(struct zt_dev *z, bool on)
{
	unsigned int tu = z->bcn_int ? z->bcn_int : 100;

	/* fw_bcn: the timer only releases buffered BC/MC once per beacon interval */
	if (on)
		hrtimer_start(&z->bcn_timer, ns_to_ktime((u64)tu * 1024 * 1000), HRTIMER_MODE_REL);
	else
		hrtimer_cancel(&z->bcn_timer);
}

/* FUN_1400081e0: one beacon down the beacon hw queue (4), then the buffered BC/MC */
static void zt_v_push_beacon(struct zt_dev *z, struct ieee80211_vif *vif, bool drain)
{
	struct sk_buff *skb = ieee80211_beacon_get_tim(z->hw, vif, NULL, NULL, 0);
	int ret;

	if (!skb) {
		dev_warn_ratelimited(&z->intf->dev, "get beacon template failed\n");
		return;
	}
	/* beacon_get sets NO_ACK; sta 0xff, hw queue 4 from fc in zt_v_fill_desc */
	zt_v_tx_meta(z, NULL, skb);
	if (vif == READ_ONCE(z->bcn_vif)) {
		struct ieee80211_hdr *h = (void *)skb->data;

		ZT_TXM(skb)->qn |= 5 << 4;
		z->bcn_sn += 0x10;	/* mac80211 leaves a beacon's number to the driver */
		h->seq_ctrl = cpu_to_le16(z->bcn_sn);
	}
	mutex_lock(&z->lock);
	ret = zt_v_tx_skb(z, skb);
	mutex_unlock(&z->lock);
	if (ret)
		z->tx_dropped++;
	else
		z->bcn_cnt++;
	dev_kfree_skb_any(skb);
	if (drain)
		zt_v_bcn_drain(z, vif);
}

/*
 * Buffered BC/MC and CSA completion. The firmware tells the host nothing about
 * DTIM (its after-DTIM hooks are empty), so this runs once per beacon interval.
 */
static void zt_v_bcn_drain(struct zt_dev *z, struct ieee80211_vif *vif)
{
	struct sk_buff *skb;

	while ((skb = ieee80211_get_buffered_bc(z->hw, vif))) {
		skb_set_queue_mapping(skb, IEEE80211_AC_VO);
		zt_mac_tx(z->hw, NULL, skb);
	}
	/* the firmware counts down in its own template and reports it in 0x0202; the
	 * mac80211 copy is only complete with fw_bcn=0 or a count that starts at 1
	 */
	if (vif->bss_conf.csa_active && ieee80211_beacon_cntdwn_is_complete(vif, 0))
		ieee80211_csa_finish(vif, 0);
}

/* BSS_CHANGED_BEACON with mod_params +0x8b set: push it once (FUN_14006c7cc) */
static void zt_v_tx_beacon(struct zt_dev *z, struct ieee80211_vif *vif)
{
	zt_v_push_beacon(z, vif, false);
}

static void zt_v_tim_iter(void *data, struct ieee80211_sta *sta)
{
	struct zt_dev *z = data;

	if (zt_sta(sta)->valid && zt_sta(sta)->vif_idx == READ_ONCE(z->fw_bcn_vif))
		zt_v_mac_set_tim(z->hw, sta, READ_ONCE(zt_sta(sta)->tim));
}

struct zt_v_fwb {
	u8 idx;
	struct ieee80211_vif *vif;
};

static void zt_v_fwb_iter(void *data, u8 *mac, struct ieee80211_vif *vif)
{
	struct zt_v_fwb *c = data;

	if (vif->type == NL80211_IFTYPE_AP && zt_vif(vif)->vif_idx == c->idx)
		c->vif = vif;
}

/*
 * Give the firmware its AP's beacon and TIM again. ADD_IF takes the number of APs
 * as the new one's beacon slot (0x610d84fc), which the remaining AP may already
 * have, and clears the slot.
 */
static void zt_v_fw_bcn_renew(struct zt_dev *z)	/* without z->lock; wiphy mutex held */
{
	struct zt_v_fwb c = { .idx = READ_ONCE(z->fw_bcn_vif) };

	if (c.idx == 0xff)
		return;
	ieee80211_iterate_active_interfaces_mtx(z->hw, IEEE80211_IFACE_ITER_NORMAL,
						zt_v_fwb_iter, &c);
	if (!c.vif)
		return;
	zt_v_tx_beacon(z, c.vif);
	ieee80211_iterate_stations_atomic(z->hw, zt_v_tim_iter, z);
}

static void zt_v_drain_iter(void *data, u8 *mac, struct ieee80211_vif *vif)
{
	struct zt_dev *z = data;

	if (vif->type == NL80211_IFTYPE_AP && vif != READ_ONCE(z->bcn_vif) &&
	    test_bit(zt_vif(vif)->vif_idx, &z->bcn_map))
		zt_v_bcn_drain(z, vif);		/* only queues */
}

/* once per beacon interval: host beacon (fw_bcn=0), then the buffered BC/MC */
/*
 * The firmware chains the beacons of two APs, and the MAC reports both as sent,
 * but only the first is on the air (measured: either one alone is). So the
 * firmware beacons for one AP and the host sends the other's as a plain frame
 * right behind it. The tick is the 0x0202 that the firmware sends with each
 * beacon while its CSA counter, vif+0xa2, is not 0: without a counter offset
 * (+0xa3) the beacon itself stays as it is (0x610db00c).
 */
#define ZT_FW_VIF(n)		(0x610faed0 + 184 * (n))
#define ZT_FW_VIF_CSA_CNT	0xa2

static void zt_v_tick_arm(struct zt_dev *z)
{
	const u8 cnt = 0xff;

	mutex_lock(&z->lock);
	if (READ_ONCE(z->alive) && z->fw_bcn_vif != 0xff)
		zt_v_mem_write(z, ZT_FW_VIF(z->fw_bcn_vif) + ZT_FW_VIF_CSA_CNT, &cnt, 1);
	mutex_unlock(&z->lock);
}

static void zt_v_tick_work(struct work_struct *w)
{
	struct zt_dev *z = container_of(w, struct zt_dev, tick_work);
	struct ieee80211_vif *vif = READ_ONCE(z->bcn_vif);

	if (!vif || !READ_ONCE(z->alive))
		return;
	/* the firmware prepares its beacon 4 ms before the TBTT; sleeping stations
	 * listen from the TBTT on
	 */
	usleep_range(4200, 4400);
	zt_v_push_beacon(z, vif, true);
	/* a real channel switch counts down to 0; the timer below takes over then */
	if (READ_ONCE(z->tick_left) < 8 && !vif->bss_conf.csa_active)
		zt_v_tick_arm(z);
}

static void zt_v_bcn_work(struct work_struct *w)
{
	struct zt_dev *z = container_of(w, struct zt_dev, bcn_work);
	struct ieee80211_vif *vif = READ_ONCE(z->bcn_vif);
	unsigned int tu = z->bcn_int ? z->bcn_int : 100;

	if (!READ_ONCE(z->bcn_map) || !READ_ONCE(z->alive))
		return;
	ieee80211_iterate_active_interfaces_atomic(z->hw, IEEE80211_IFACE_ITER_NORMAL,
						   zt_v_drain_iter, z);
	if (!vif)
		return;
	if (READ_ONCE(z->fw_bcn_vif) == 0xff) {		/* fw_bcn=0 */
		zt_v_push_beacon(z, vif, true);
	} else if (time_after(jiffies, READ_ONCE(z->tick_when) + 2 * msecs_to_jiffies(tu) + 1)) {
		zt_v_push_beacon(z, vif, true);
		if (!vif->bss_conf.csa_active)
			zt_v_tick_arm(z);
	}
}

static const struct ieee80211_ops zt_mac_ops = {
	.start = zt_mac_start,
	.stop = zt_mac_stop,
	.add_interface = zt_mac_add_interface,
	.remove_interface = zt_mac_remove_interface,
	.config = ZT_MAC_CONFIG_OP,
	.tx = zt_mac_tx,
	.configure_filter = zt_mac_configure_filter,
	/* TXQ path is mandatory: alloc_hw checks for wake_tx_queue */
	.wake_tx_queue = zt_mac_wake_tx_queue,
	.bss_info_changed = zt_v_bss_info_changed,
	/* passive scan: listen for beacons, no probe requests */
	.sw_scan_start = zt_mac_sw_scan_start,
	.sw_scan_complete = zt_mac_sw_scan_complete,
	.ampdu_action = zt_v_mac_ampdu_action,
	.set_key = zt_v_mac_set_key,
	.sta_add = zt_v_mac_sta_add,
	.sta_remove = zt_v_mac_sta_remove,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
	.link_sta_rc_update = zt_v_mac_sta_rc_update,
#else
	.sta_rc_update = zt_v_mac_sta_rc_update,
#endif
	.get_txpower = zt_v_mac_get_txpower,
	.sta_statistics = zt_v_mac_sta_statistics,
	.get_survey = zt_v_mac_get_survey,
	.set_rts_threshold = zt_v_mac_set_rts,
	.set_tim = zt_v_mac_set_tim,
	.conf_tx = zt_v_mac_conf_tx,
	/* single channel: mac80211 chanctx emulation */
	.add_chanctx = ieee80211_emulate_add_chanctx,
	.remove_chanctx = ieee80211_emulate_remove_chanctx,
	.change_chanctx = ieee80211_emulate_change_chanctx,
	.switch_vif_chanctx = ieee80211_emulate_switch_vif_chanctx,
};

/* one channel; a third AP is a fatal firmware assert (0x610d84f2) */
static const struct ieee80211_iface_limit zt_limits[] = {
	{ .max = 1, .types = BIT(NL80211_IFTYPE_STATION) },
	{ .max = 2, .types = BIT(NL80211_IFTYPE_AP) },
};

static const struct ieee80211_iface_combination zt_comb = {
	.limits = zt_limits,
	.n_limits = ARRAY_SIZE(zt_limits),
	.max_interfaces = 3,
	.num_different_channels = 1,
	.beacon_int_infra_match = true,	/* one beacon interval register, 0x26b00064 */
};

static void zt_mac_register(struct zt_dev *z)
{
	struct ieee80211_hw *hw;
	int ret, i;

	hw = ieee80211_alloc_hw(sizeof(struct zt_dev *), &zt_mac_ops);
	if (!hw) {
		dev_err(&z->intf->dev, "mac80211: alloc_hw failed\n");
		return;
	}
	*(struct zt_dev **)hw->priv = z;
	z->hw = hw;
	hw->vif_data_size = sizeof(struct zt_vif);
	hw->sta_data_size = sizeof(struct zt_sta);

	/*
	 * RX signal is in dBm. ieee80211_bss_info_update() hands rx_status->signal
	 * to cfg80211 only with this flag; without it scan results have no signal.
	 */
	ieee80211_hw_set(hw, SIGNAL_DBM);
	/* "ztop_none_rc": firmware LMAC picks the rates */
	ieee80211_hw_set(hw, HAS_RATE_CONTROL);
	/* FUN_140003f60: aggregation always on, 64-subframe windows (descinfo +0xa/+0xe) */
	ieee80211_hw_set(hw, AMPDU_AGGREGATION);
	hw->max_rx_aggregation_subframes = 64;
	hw->max_tx_aggregation_subframes = 64;
	ieee80211_hw_set(hw, WANT_MONITOR_VIF);
	hw->wiphy->features |= NL80211_FEATURE_ACTIVE_MONITOR;
	hw->wiphy->flags |= WIPHY_FLAG_HAS_CHANNEL_SWITCH;	/* AP: see 0x0202 */
	/*
	 * No SUPPORTS_PS: with SET_PS_MODE 0x0030 the firmware dozes (0x610d1048) but
	 * never wakes for a beacon, and the link is lost within 3 s. After earlier
	 * traffic a stale flag (0x610fb444 bit 3) keeps it awake, and it only tells the
	 * AP that it sleeps. The Windows driver never sends it either (0x140006bb0).
	 */
	hw->wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION) | BIT(NL80211_IFTYPE_MONITOR);
	hw->wiphy->interface_modes |= BIT(NL80211_IFTYPE_AP);
	/* vendor FUN_140003f60 hw flags that do not change the TX skb shape;
	 * TX_AMSDU / TX_FRAG_LIST come with the TX path (2048 B linear buffer)
	 */
	ieee80211_hw_set(hw, SPECTRUM_MGMT);
	ieee80211_hw_set(hw, SUPPORT_FAST_XMIT);
	ieee80211_hw_set(hw, SUPPORTS_HT_CCK_RATES);
	ieee80211_hw_set(hw, SUPPORTS_AMSDU_IN_AMPDU);
	/* vendor rwnx_handle_dynparams 0x140004354; BIP stays in software */
	ieee80211_hw_set(hw, MFP_CAPABLE);
	if (zt_band_init(z, &zt_band_2ghz) || zt_band_init(z, &zt_band_5ghz)) {
		dev_err(&z->intf->dev, "mac80211: no memory for the bands\n");
		ieee80211_free_hw(hw);
		z->hw = NULL;
		return;
	}
	dev_dbg(&z->intf->dev,
		"vendor caps: HT40 SGI LDPC STBC GF, VHT80 MCS0-9, HE MCS0-11, %ux%u\n",
		ZT_TX_NSS, ZT_RX_NSS);
	hw->queues = 4;
	hw->max_mtu = ZT_MAX_MTU;
	SET_IEEE80211_PERM_ADDR(hw, z->mac);
	for (i = 0; i < ARRAY_SIZE(z->macs); i++) {
		static const u8 flip[] = { 0, 0x02, 0x06 };	/* within ZT_MAC_MASK */

		ether_addr_copy(z->macs[i].addr, z->mac);
		z->macs[i].addr[0] ^= flip[i];
	}
	hw->wiphy->addresses = z->macs;
	hw->wiphy->n_addresses = ARRAY_SIZE(z->macs);
	hw->wiphy->iface_combinations = &zt_comb;
	hw->wiphy->n_iface_combinations = 1;
	/*
	 * The wiphy needs its parent device, or cfg80211_get_drvinfo() (ethtool
	 * driver info, queried by NetworkManager) dereferences NULL.
	 */
	SET_IEEE80211_DEV(hw, &z->intf->dev);

	ret = ieee80211_register_hw(hw);
	if (ret) {
		dev_err(&z->intf->dev, "mac80211: register_hw failed: %d\n", ret);
		ieee80211_free_hw(hw);
		z->hw = NULL;
		return;
	}
	dev_info(&z->intf->dev, "mac80211 registered\n");
}

static void zt_mac_unregister(struct zt_dev *z)
{
	if (!z->hw)
		return;
	WRITE_ONCE(z->mac_started, false);	/* no RX into an unregistered hw */
	ieee80211_unregister_hw(z->hw);
	ieee80211_free_hw(z->hw);
	z->hw = NULL;
}

/* ------------------------------------------------------------------ probe */

static int zt_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	struct usb_host_interface *alt = intf->cur_altsetting;
	struct zt_dev *z;
	int i, ret;

	dev_dbg(&intf->dev, "probing %04x:%04x (iface %d)\n",
		le16_to_cpu(udev->descriptor.idVendor),
		le16_to_cpu(udev->descriptor.idProduct), alt->desc.bInterfaceNumber);

	z = kzalloc(sizeof(*z), GFP_KERNEL);
	if (!z)
		return -ENOMEM;
	z->udev = udev;
	z->intf = intf;
	kref_init(&z->ref);
#ifdef ZT9612_DEBUG
	z->misc_id = -1;
#endif
	z->mac = kmalloc(6, GFP_KERNEL);
	if (!z->mac) {
		kfree(z);
		return -ENOMEM;
	}
	mutex_init(&z->lock);
	z->rx_filter = zt_rx_filter(0);
	init_waitqueue_head(&z->rx_wait);
	init_completion(&z->rx_done);
	z->alive = true;		/* USB I/O allowed from here on */
	INIT_DELAYED_WORK(&z->hb_work, zt_hb_work);
	INIT_DELAYED_WORK(&z->rx_watch, zt_rx_watch);
	INIT_WORK(&z->tx_work, zt_tx_work);
	INIT_WORK(&z->ba_work, zt_v_ba_work);
	spin_lock_init(&z->ba_lock);
	INIT_WORK(&z->tim_work, zt_v_tim_work);
	INIT_WORK(&z->rc_work, zt_v_rc_work);
	for (i = 0; i < ZT_INJ_PEERS; i++)
		z->inj[i].sta = 0xff;
	z->mon_inst = 0xff;
	z->fw_bcn_vif = 0xff;
	spin_lock_init(&z->tim_lock);
	spin_lock_init(&z->surv_lock);
	INIT_WORK(&z->bcn_work, zt_v_bcn_work);
	INIT_WORK(&z->tick_work, zt_v_tick_work);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
	hrtimer_setup(&z->bcn_timer, zt_v_bcn_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
#else
	hrtimer_init(&z->bcn_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	z->bcn_timer.function = zt_v_bcn_timer;
#endif
	spin_lock_init(&z->hid_lock);
	skb_queue_head_init(&z->txq);
	spin_lock_init(&z->txq_lock);

	for (i = 0; i < alt->desc.bNumEndpoints; i++) {
		struct usb_endpoint_descriptor *ep = &alt->endpoint[i].desc;

		if (usb_endpoint_num(ep) == EP_OUT_NUM && usb_endpoint_dir_out(ep) &&
		    usb_endpoint_is_bulk_out(ep))
			z->ep_out = ep->bEndpointAddress;
		if (usb_endpoint_num(ep) == EP_IN_NUM && usb_endpoint_dir_in(ep) &&
		    usb_endpoint_is_bulk_in(ep))
			z->ep_in = ep->bEndpointAddress;
		/* EP5-OUT: frame TX */
		if (usb_endpoint_num(ep) == EP_TX_NUM && usb_endpoint_dir_out(ep) &&
		    usb_endpoint_is_bulk_out(ep))
			z->ep_tx = ep->bEndpointAddress;
		dev_dbg(&intf->dev, "ep %#04x %s\n", ep->bEndpointAddress,
			usb_endpoint_dir_in(ep) ? "IN" : "OUT");
	}
	if (!z->ep_out || !z->ep_in) {
		ret = -ENODEV;
		goto err;
	}
	if (!z->ep_tx)
		dev_warn(&intf->dev, "EP%u-OUT not found, no frame TX\n", EP_TX_NUM);

	z->tx = kmalloc(ZT_TX_BUF_SIZE, GFP_KERNEL);
	z->pl = kmalloc(MAX_PAYLOAD, GFP_KERNEL);
	z->rx = kmalloc(ZT_RX_BUF_SIZE, GFP_KERNEL);
	z->txd = kmalloc(ZT_TX_BUF_SIZE, GFP_KERNEL);
	if (!z->tx || !z->pl || !z->rx || !z->txd) {
		ret = -ENOMEM;
		goto err;
	}
	ret = zt_v_txe_init(z);
	if (ret)
		goto err;
	ret = kfifo_alloc(&z->rx_fifo, RX_FIFO_SIZE, GFP_KERNEL);
	if (ret)
		goto err;

	usb_set_intfdata(intf, z);

	ret = zt_boot(z);
	if (ret) {
		dev_err(&intf->dev, "firmware boot failed: %d\n", ret);
		goto err_kfifo;
	}
	dev_info(&intf->dev, "firmware loaded\n");

	ret = zt_run_init(z);
	if (ret) {
		dev_err(&intf->dev, "init sequence failed: %d\n", ret);
		goto err_kfifo;
	}

	z->last_hb = jiffies;
	ret = zt_rx_start(z);
	if (ret) {
		dev_err(&intf->dev, "rx urb start failed: %d\n", ret);
		goto err_kfifo;
	}
	schedule_delayed_work(&z->hb_work, msecs_to_jiffies(HB_INTERVAL_MS));

	if (zt_rx_restart(z)) {
		ret = -ENODEV;
		goto err_kfifo;
	}

#ifdef ZT9612_DEBUG
	z->misc_id = ida_alloc(&zt_misc_ida, GFP_KERNEL);
	if (z->misc_id >= 0) {
		snprintf(z->misc_name, sizeof(z->misc_name), DRV_NAME "-%d", z->misc_id);
		z->misc.minor = MISC_DYNAMIC_MINOR;
		z->misc.name = z->misc_name;
		z->misc.fops = &zt_fops;
		z->misc.parent = &intf->dev;
		z->misc.mode = 0660;
		ret = misc_register(&z->misc);
		if (ret) {
			ida_free(&zt_misc_ida, z->misc_id);
			z->misc_id = -1;
		}
	} else {
		ret = z->misc_id;
	}
	if (z->misc_id < 0)
		dev_warn(&intf->dev, "debug device not registered: %d\n", ret);
	else
		dev_info(&intf->dev, "debug: /dev/%s\n", z->misc_name);
#endif

	zt_mac_register(z);
	zt_dbg_init(z);
	return 0;

err_kfifo:
	usb_set_intfdata(intf, NULL);
	WRITE_ONCE(z->alive, false);
	cancel_delayed_work_sync(&z->hb_work);
	if (zt_rx_stop(z))		/* leaked, avoid use-after-free */
		return ret;
	kfifo_free(&z->rx_fifo);
err:
	kfree(z->tx);
	zt_v_txe_free(z);
	kfree(z->txd);
	kfree(z->pl);
	kfree(z->rx);
	kfree(z->mac);
	kfree(z);
	return ret;
}

static void zt_disconnect(struct usb_interface *intf)
{
	struct zt_dev *z = usb_get_intfdata(intf);

	usb_set_intfdata(intf, NULL);
	if (!z)
		return;

	/* Order matters:
	 * 1) alive = 0: zt_send / zt_recv / heartbeat start no more USB I/O;
	 * 2) stop the background work;
	 * 3) remove the user-space and mac80211 entry points;
	 * 4) reap the RX URBs (bounded wait, see zt_rx_stop).
	 */
	WRITE_ONCE(z->alive, false);
	if (z->txe)
		wake_up_all(&z->txe_wait);	/* zt_v_txe_get sees !alive */
	cancel_work_sync(&z->tx_work);		/* finish in-flight TX submission */
	zt_v_txe_kill(z);
	cancel_work_sync(&z->ba_work);
	skb_queue_purge(&z->txq);
	spin_lock_irq(&z->txq_lock);
	z->txq_acs = 0;
	spin_unlock_irq(&z->txq_lock);
	cancel_delayed_work_sync(&z->hb_work);
	wake_up_interruptible_all(&z->rx_wait);	/* wake blocked read() */

#ifdef ZT9612_DEBUG
	if (z->misc_id >= 0) {
		misc_deregister(&z->misc);	/* no new opens after this */
		ida_free(&zt_misc_ida, z->misc_id);
		z->misc_id = -1;
	}
#endif
	zt_mac_unregister(z);		/* also removes the debugfs files */
	/* works mac80211 callbacks queue; none can be queued again after unregister */
	cancel_work_sync(&z->tim_work);
	cancel_work_sync(&z->rc_work);
	cancel_work_sync(&z->tick_work);
	cancel_work_sync(&z->bcn_work);
	cancel_work_sync(&z->tx_work);
	cancel_work_sync(&z->ba_work);

	if (zt_rx_stop(z)) {
		dev_warn(&intf->dev, "disconnected (teardown incomplete, instance leaked)\n");
		return;
	}
	dev_dbg(&intf->dev, "disconnected\n");
	kref_put(&z->ref, zt_delete);	/* an open debug file may hold the last one */
}

static void zt_delete(struct kref *ref)
{
	struct zt_dev *z = container_of(ref, struct zt_dev, ref);

	kfifo_free(&z->rx_fifo);
	zt_v_txe_free(z);
	kfree(z->tx);
	kfree(z->txd);
	kfree(z->pl);
	kfree(z->rx);
	kfree(z->mac);
	kfree(z);
}

static const struct usb_device_id zt_id_table[] = {
	{ USB_DEVICE(ZT_VID, ZT_PID) },
	{ }
};
MODULE_DEVICE_TABLE(usb, zt_id_table);

static struct usb_driver zt_driver = {
	.name		= DRV_NAME,
	.id_table	= zt_id_table,
	.probe		= zt_probe,
	.disconnect	= zt_disconnect,
};

module_usb_driver(zt_driver);

MODULE_AUTHOR("Spkicn <Spkicn@users.noreply.github.com>");
MODULE_AUTHOR("h4rm0n1c <5162945+h4rm0n1c@users.noreply.github.com>");
MODULE_DESCRIPTION("ZTOP ZT9612U (ACEV100) USB Wi-Fi 6 driver");
MODULE_VERSION("0.4.2");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE("zt9612_fw.bin");
MODULE_FIRMWARE("zt9612_settings.bin");
