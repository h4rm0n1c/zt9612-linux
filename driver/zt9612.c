// SPDX-License-Identifier: GPL-2.0-only
/*
 * zt9612.c - Linux driver for ZT9612U (ZTOP / 兆通微 ACEV100) USB WiFi adapter
 *
 * M1 + M2:
 *   - 固件装载：批量写 488B 块 / 末块整段 XOR16 校验 / 配置块 / RUN
 *   - IPC 一问一答：每条等对应 CFM（RESET -> VERSION -> 设信道 -> START(约 6.5s) -> 配置）
 *   - 5 秒心跳 0x05c2（载荷为纯 ASCII），否则固件看门狗复位、设备退回光盘模式
 *   - /dev/zt9612 字符设备：原始报文通道，报文头 "WLAN" + u16 hlen + u16 type
 *
 * 协议来自 USB 抓包与实验记录：结论见仓库 CHANGELOG 与 re/REPORT*.md、re/DRIVER_PROGRESS.md
 * （re/ 为本地保留目录，不随公开仓库发布）。 */
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/usb.h>
#include <linux/firmware.h>
#include <linux/delay.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/debugfs.h>
#include <linux/kfifo.h>
#include <linux/poll.h>
#include <linux/wait.h>
#include <linux/completion.h>
#include <linux/workqueue.h>
#include <linux/time.h>
#include <linux/time64.h>
#include <linux/etherdevice.h>
#include <linux/unaligned.h>
#include <net/mac80211.h>

#define DRV_NAME	"zt9612"

#define ZT_VID		0x350B
#define ZT_PID		0x9612
#define EP_OUT_NUM	8
#define EP_IN_NUM	4
#define EP_NTF_NUM	2		/* EP2-IN：厂商 TX 期间每次都在读的 6 字节通知通道（见 ntf_log） */

#define ZT_BLOCK_SIZE	488
#define SETTINGS_ADDR	0x210CE700
#define MAX_FRAME	1024		/* /dev 调试通道与内部接收缓冲的帧上限 */
#define MAX_PAYLOAD	(MAX_FRAME - 8)
/*
 * TX 缓冲必须容得下满尺寸的 802.11 数据帧。
 *
 * 实测教训（2026-09-27，长期被误判为"设备限制"）：
 *   TX 路径沿用了 MAX_FRAME=1024，于是 `zt_tx_frame()` 的上限是
 *   1024 - 28(描述符) - 8(WLAN 头) = **988 字节**；超过的帧被驱动**直接丢弃**
 *   （`tx_dropped++`，见 zt_tx_one()），而且不报错。
 *   后果：主机发不出满尺寸段（MTU 1500 → 802.11 帧 ≈1534 字节）——
 *   下载方向看不出来（主机只回 ACK），但**上传几乎完全不通**：
 *   实测修复前 upload 0.05 Mbit/s vs download 10.48 Mbit/s（Cloudflare 测速口同口径）。
 *   同一条 ~1030 字节阈值也被误记成"设备收帧上限"：其实设备**完全能**收大帧——
 *   下载时 rxdbg 采样 14095 帧里 98.9% >1030 字节、主峰 1558 字节（满尺寸数据帧）。
 *   ping payload ≥1000 的 100% 丢包是**发不出去**（请求被丢），不是收不回来。
 *
 * 因此 TX 单独给 2048：最大帧 = 2048 - 28 - 8 = 2012 字节，足够放下 1500 MTU 的段。
 */
#define ZT_TX_BUF_SIZE	2048		/* TX 缓冲（z->tx / z->txd） */
#define ZT_TX_MAX_FRAME	(ZT_TX_BUF_SIZE - TX_DESC_LEN - 8)
/*
 * r39：调试通道（`ZT_IOC_TXRAW` / debugfs `tx_raw` / `/dev/zt9612` 的 `write()`）
 * 单次可发的字节上限，**独立于**数据面的 `ZT_TX_BUF_SIZE`。
 *
 * 动机：这两个通道原本共用一个 2048 的上限，于是**无法逐字节回放**我们自己或厂商的
 * 多单元 bulk（我们的致命形态是 3192 字节、厂商抓包里是 3200/4808 字节）。
 * r39 实测：2048 以内能发出的多单元样本（我们的复刻 1888、厂商实抓 1888）**都不触发**
 * 固件断言 ⇒ 必须能发 >2048 的形态才能继续判别。上限取 8192 = 厂商驱动的
 * `tx_agg_max_len`（也是固件侧的安全上限，见文件头注释）。
 */
#define ZT_TXRAW_MAX	8192
/* tx_work: next_txq() rounds per access category and pass */
#define ZT_TXQ_MAX_ROUNDS	128
/*
 * RX 缓冲必须容得下一个满尺寸的 802.11 数据帧，不能按"扫描帧都不大"来定。
 * 实测（2026-09-26）：MAX_FRAME=1024 时，ping payload ≥ 900 字节（MPDU≈968）
 * 的回复一个字节都上不了栈 —— 空口收到了，URB 缓冲装不下就直接丢，
 * 表现为 TCP/TLS 大包完全不通（MTU 声明 1500，实际可用约 917）。
 * 现在按最坏情况给：2304(MSDU 上限) + 24(MAC 头) + 8(LLC/SNAP) + 8(CCMP) + 8(WLAN 头)。
 */
/* fw uploads frames up to frmlen 0x2000 (rxl upload 0x610d7a82) + 8 hdr + 52 desc + 4 pad */
#define ZT_RX_BUF_SIZE	(0x2000 + 0x100)
#define ZT_RX_MAX_FRAME	2048		/* 单帧硬上限（超过按脏帧丢弃） */
/*
 * 接口 MTU 上限。
 *
 * 历史：曾按"设备每帧只能处理约 1 KB"的观测（ping payload 905 通、920 丢）把它设成 900，
 * 想借此逼内核不用 1500 字节的段。实测（2026-09-26）证明这样做得不偿失：
 *   * 1500 字节 MTU 下 TCP 下载正常（RX 缓冲修好后中位数约 4.2 Mbit/s，
 *     比 900 下的 3.2 Mbit/s 还高）；
 *   * 而 MTU 上限 900 会让 **IPv6 完全不可用**（IPv6 要求 MTU ≥1280，
 *     也是 mac80211 的硬下限），接口再也拿不到 IPv6 地址。
 * 因此上限回到标准值：不做设备特有限制。
 * 那段 905 字节天花板已于 2026-09-27 定案：是**驱动自己 TX 侧的上限**（见 ZT_TX_BUF_SIZE 注释），
 * 与设备无关，也不影响 TCP 数据面。
 */
#define ZT_MAX_MTU	1500
#define RX_FIFO_SIZE	(64 * 1024)
#define HB_INTERVAL_MS	5000

/* M3.2 扫描 */
#define ZT_MAX_SCAN_CH	48		/* 2.4G 14 + 5G 25；厂商一轮扫 39 个信道，留余量 */
#define ZT_SCAN_DWELL_MS 120		/* 每信道停留时间 */
#define T_RX_DATA0	0x0000		/* RX 数据帧（描述符 48 字节） */
#define T_RX_DATA4	0x0004		/* RX 数据帧（描述符 52 字节） */

/* M3.4 TX 数据路径（从抓包还原，见 re/REPORT_M32_RX_PATH.md 与 analyze_tx.py）
 *   EP5-OUT + WLAN 帧 type=0x0000，28 字节描述符后接 802.11 帧
 *   描述符: +0x00 u32 0xffffffff | +0x04 u16 帧长 | +0x06 u16 0x0700
 *           +0x08 u16 0xff00 | +0x0a u16 0x0005 | +0x0e u16 序号
 *           +0x1a u16 0x003f
 */
#define EP_TX_NUM	5
#define TX_DESC_LEN	28
#define TX_TYPE_DATA	0x0000		/* TX 数据帧的 WLAN type（与 RX 侧 0x0000 同值） */
#define ZT_MAX_PEND_TXQ	16		/* wake_tx_queue 一次最多登记几个待处理队列 */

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

struct zt_dev {
	/* vendor_ctl: TX metadata of the frame being built (FUN_140008ec8 sw_txhdr) */
	const void		*tx_meta;
	/* host ids 1..31 for frames that need a firmware confirm (FUN_140009658) */
	spinlock_t		hid_lock;
	struct sk_buff		*hid_skb[32];
	unsigned long		hid_when[32];
	u8			hid_next;
	/* MM_PRIMARY_TBTT_IND -> beacon push (FUN_1400048c0 -> FUN_1400081e0) */
	struct work_struct	bcn_work;
	struct ieee80211_vif	*bcn_vif;
	bool			bcn_on;
	u32			tbtt_cnt, ackrep_cnt, bcn_cnt, rx_multi;
	u32			rrm_cnt;		/* 0x0601 per-station statistics seen */
	u16			tx_rate_cfg[10];	/* 0x0601 current TX rate per fw sta_idx */
	/* 0x020c channel survey, cumulative per channel (ms) */
	spinlock_t		surv_lock;
	struct { u16 freq; s8 noise; u64 time, busy; } surv[64];
	u32			surv_cnt;
	unsigned long		tx_rate_when[10];
	u32			rx_v_drop[4];
	u32			rx_bcn_ours;
	u32			bcnloss_cnt;	/* MM_CONNECTION_LOSS_IND seen */
	/* vendor TX engine (FUN_140030a04/FUN_14003120c/FUN_140031854), v_async */
	struct zt_txe		*txe;		/* ZT_TXE_N aggregate controls */
	struct work_struct	ba_work;	/* none_tx_status BA starts, out of irq */
	spinlock_t		ba_lock;
	int			ba_n;
	struct { u8 a1[ETH_ALEN], a2[ETH_ALEN], tid; } ba_q[8];
	struct zt_txe		*txe_cur;	/* being filled */
	unsigned long		txe_free;	/* bitmap of idle controls */
	spinlock_t		txe_lock;
	wait_queue_head_t	txe_wait;
	struct usb_anchor	txe_anchor;
	atomic_t		txe_inflight;	/* units submitted, not completed */
	bool			txe_stopped;	/* mac80211 queues stopped by us */
	u32			txe_xfers, txe_units, txe_multi, txe_err;	/* diag: beacons from 02:00:00:00:* */	/* fcs, decr_err, prot-but-unenc, bad decr_type */
	/* beacon timer (fw_bcn) / host ids (ack_rep): see zt_v_bcn_timer / zt_v_tx_meta */
	struct hrtimer		bcn_timer;
	u16			bcn_int;	/* TU */
	unsigned long		tbtt_last;	/* jiffies of the last MM_PRIMARY_TBTT_IND */
	u32			ipc_hist[2048];	/* debugfs ipc_hist: per msg id (task<<8 | idx) */
	/* vendor_ctl: set_tim is atomic; the vendor sends MM 0x42 non-blocking */
	struct work_struct	tim_work;
	spinlock_t		tim_lock;
	struct zt_tim_req	tim_q[16];
	u8			tim_head, tim_tail;
	struct usb_device	*udev;
	struct usb_interface	*intf;
	u8			ep_out;
	u8			ep_in;
	u8			*tx;
	u8			*pl;
	u8			*rx;
	u8			*mac;

	struct urb		*rx_urb;
#define ZT_RX_URBS_MAX	64
#define ZT_RX_URBS	16	/* bulk-IN reads kept in flight (vendor pool 0x180) */
	struct urb		*rx_urbs[ZT_RX_URBS_MAX];
	int			rx_n;
	atomic_t		rx_pending;
	u8			*rx_buf;
	struct kfifo		rx_fifo;
	wait_queue_head_t	rx_wait;
	bool			rx_running;
	bool			alive;		/* 拔出/卸载后置 0，停止一切 USB IO */
	bool			mac_started;	/* hw 是否已 start（drv_start/drv_stop），RX 注入的门控 */
	struct completion	rx_done;	/* 在途 rx_urb 回收信号（D9） */

	/*
	 * 实验（对应 re/REPORT_TX_RE.md 的 C1）：EP2-IN 的 6 字节通知通道。
	 * 厂商驱动在每一次 EP5-OUT 前后都在读它；本驱动此前完全没有接管。
	 * 假设：固件要等主机取走通知才放行下一帧 —— 若是这样，仅"读起来"就能提高 TX 吞吐
	 * （实测厂商 Windows 驱动上传 95.3 Mbit/s vs 本驱动 3.65 Mbit/s）。
	 */
	u8			ep_ntf;
	bool			ntf_is_int;
	u8			ntf_interval;
	struct urb		*ntf_urb;
	u8			*ntf_buf;
	bool			ntf_running;
	struct completion	ntf_done;
	unsigned long		ntf_count;
	unsigned long		ntf_bytes;
	unsigned long		ntf_log_left;

	struct delayed_work	hb_work;
	unsigned long		last_hb;
	u32			hb_seq;

	/* M3.2 扫描：hw_scan 在工作队列里逐个信道切换，期间把 RX 帧交给 mac80211 */
	struct work_struct	scan_work;
	u16			scan_freqs[ZT_MAX_SCAN_CH];
	int			scan_nfreqs;
	u16			scan_freq;
	bool			scan_active;
	bool			scan_aborted;
	bool			scan_running;

	/* M3.4 TX：EP5-OUT + 28 字节描述符 */
	u8			ep_tx;
	u8			*txd;
	u16			tx_seq;
	unsigned long		tx_frames;
	/* 实验：固件站点会话（见 sta_add_en / re/REPORT_STA_ADD_LAYOUT.md） */
	u8			sta_idx;	/* MM_STA_ADD_CFM 分配的站点索引 */
	bool			sta_valid;
	u16			sta_aid;
	u8			sta_bssid[6];
	unsigned long		sta_add_ok;
	unsigned long		sta_add_fail;
	/* 实验：固件密钥（见 key_en / key_rx_en，re/DRIVER_PROGRESS.md 第 19 轮） */
	bool			key_installed;	/* 任一 KEY_ADD 成功后置位，断开清除 */
	u8			key_cipher_fw;	/* 最后装入的固件 cipher（RX 剥离臂用） */
	u8			key_hw_idx;	/* KEY_ADD_CFM 回的固件 key 槽位（DEL 用） */
	unsigned long		key_add_ok;
	unsigned long		key_add_fail;
	unsigned long		key_del_skip;	/* DISABLE_KEY 未下发固件的次数 */
	unsigned long		key_sw_skip;	/* key_en=2 臂：拒绝装固件 key 的次数 */
	u32			rx_key_seen;	/* 装 key 后收到的 protected 数据帧 */
	u32			rx_key_arm[4];	/* key_rx_en 各臂实际处理帧数 */
	u32			rx_key_short;	/* 臂1：帧太短没剥的帧数 */
	/* 实验：A-MPDU 聚合（见 ampdu_en） */
	u16			tx_buf_size;	/* 运行期 TX 缓冲长度（聚合时更大） */
	u8			ba_tid;
	bool			ba_valid;
	/*
	 * r40 安全阀：**一次聚合 bulk 失败（-71/-19 那一类）之后停止打包**。
	 * 理由：失败说明已经进入固件的致命区（短单元或链路已劣化），此时继续打包
	 * 会把"一次断言死亡"升级成文档 D6 的 -110 深挂死（今天实测过一次，要拔插）。
	 * 下一次成功建立 BA 会话时清零（会随重连自动恢复）。
	 */
	bool			agg_stop;
	unsigned long		ba_add_ok;
	unsigned long		ba_add_fail;
	unsigned long		ba_rx_start;
	unsigned long		ba_rx_stop;
	unsigned long		tx_agg_xfers;	/* 聚合：一次传输里装多个 MPDU 的次数 */
	unsigned long		tx_agg_mpdus;	/* 聚合：被聚合发送的 MPDU 总数 */
	u32			tx_agg_last_bulk_us; /* 聚合：最近一次 bulk OUT 的 USB 耗时（诊断） */
	unsigned long		tx_legacy_frames;	/* 走传统 .tx 路径的帧数（实测主路径） */
	unsigned long		tx_txq_frames;	/* 走 TXQ（wake_tx_queue）路径的帧数 */
	unsigned long		tx_agg_attempts;/* 聚合：尝试打包的次数（受 agg_max_xfers 限制） */
	unsigned long		tx_agg_multi;	/* 聚合：真正装了 >1 个单元的传输次数 */
	unsigned long		tx_agg_last;	/* 聚合：上次传输的 jiffies（agg_gap_us 节流用） */
	/* r43 聚合拥塞预测（见 agg_pred_us 的说明） */
	unsigned long		agg_pred_until;	/* 冷却截止 jiffies；当前时间在此之前 = 不打包 */
	unsigned long		agg_pred_hits;	/* 预测器触发次数（诊断） */
	u32			agg_pred_last_us; /* 触发时记录的 bulk 耗时（诊断） */
	unsigned long		tx_probes;
	unsigned long		scan_probe_skip;	/* DFS/NO_IR 信道跳过的主动探测数 */
	unsigned long		scan_ch_5g;		/* 本次扫描实际切到的 5G 信道数 */
	unsigned long		rx_frames_5g;		/* 描述符频率 > 2500 的 RX 帧数 */
	unsigned long		rx_beacons;
	unsigned long		rx_probe_resp;
	/* 观测：扫描期间收到的帧类型分布 + 未识别的 IPC 消息 id */
	unsigned long		rx_type_cnt[5];	/* 0:0x0000 1:0x0004 2:0x0100 3:0x0300 4:其它 */
	u16			last_other_type;
	u16			unk_ids[4];
	unsigned long		unk_cnt[4];
	/* 观测：设备发来的所有 IPC 消息 id（对比厂商抓包，找缺失的通知） */
	u16			seen_ids[16];
	unsigned long		seen_cnt[16];
	/* 观测：RX 状态量的来源（描述符真值 vs 兜底），扫描结束时打印 */
	unsigned long		rx_freq_desc;	/* 用描述符 +0x2A 频率的帧数 */
	unsigned long		rx_freq_fb;	/* 描述符频率不可用 → 退回扫描信道 */
	unsigned long		rx_freq_ne_scan;/* 描述符频率 != 当前扫描信道 */
	unsigned long		rx_rssi_fb;	/* RSSI 越界 → 退回 -50 的帧数 */

	struct miscdevice	misc;
	bool			misc_ok;

	struct ieee80211_hw	*hw;
	unsigned long		tx_dropped;
	/* M3.3：mac80211 的发送队列 + 提交工作。.tx 可能在软中断上下文被调用，
	 * 而 usb_bulk_msg() 会睡眠，所以入队与提交必须分开。 */
	struct sk_buff_head	txq;
	struct work_struct	tx_work;
	unsigned long		tx_path_frames;
	/* v0.3 阶段 B：TX status 上报计数（观测用） */
	unsigned long		tx_status_reports;
	unsigned long		tx_status_ack;
	bool			tx_status_last_ack;
	/* wake_tx_queue 只登记"哪个队列有活"，提交在 tx_work 里做 */
	struct ieee80211_txq	*txq_pend[ZT_MAX_PEND_TXQ];
	int			txq_n;
	spinlock_t		txq_lock;
	unsigned long		txq_overflow;
	unsigned long		txq_wakes;	/* r34: wake_tx_queue 调用次数（含重复登记） */
	unsigned long		txq_works;	/* r34: tx_work 实际运行次数 */

	struct mutex		lock;
	u32			rx_filter;	/* MM_SET_FILTER value, rwnx_send_set_filter formula */
	u32			rx_filter_or;	/* debugfs rx_filter_or: extra NXMAC bits (experiments) */
	unsigned int		fif_last;
	u32			desc_dump;	/* debugfs: hex-dump the next N RX descriptors */
	u8			fw_vif_type;	/* firmware VIF type of instance fw_vif_inst (0 = STA) */
	u8			fw_vif_inst;
	bool			fw_vif_valid;
};

static void zt_v_bcn_work(struct work_struct *w);
static void zt_v_bcn_arm(struct zt_dev *z, bool on);
static void zt_v_bcn_drain(struct zt_dev *z, struct ieee80211_vif *vif);
static void zt_v_rrm_stat(struct zt_dev *z, const u8 *p, int len);
static void zt_v_survey(struct zt_dev *z, const u8 *p, int len);
static enum hrtimer_restart zt_v_bcn_timer(struct hrtimer *t);

/*
 * zt_ind_rx_beacon_loss (FUN_140004860 -> FUN_140017ba0): find the vif whose index
 * matches params[0] and call ieee80211_beacon_loss (FUN_140059eec). The firmware
 * filters the associated BSS's beacons in station mode (measured 2026-12-23: 0 of
 * ~50 reach the host in 5 s, all of them in monitor mode), so mac80211 is told
 * the vif is BEACON_FILTER and leaves loss detection to this indication.
 */
struct zt_v_bl {
	u8 idx;
};

static void zt_v_bcn_loss_iter(void *data, u8 *mac, struct ieee80211_vif *vif);

static void zt_v_ack_report(struct zt_dev *z, const u8 *p, int len);
static void zt_tx_one_sync(struct zt_dev *z, struct ieee80211_hw *hw, struct sk_buff *skb,
			   bool legacy);
static int zt_v_tx_skb(struct zt_dev *z, struct sk_buff *skb);
static void zt_v_free(struct zt_dev *z, struct ieee80211_hw *hw, struct sk_buff *skb);

static void zt_note_msg(struct zt_dev *z, const u8 *frame, int len);
static int zt_scan_setup(struct zt_dev *z);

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
	 NXMAC_ACCEPT_BROADCAST | NXMAC_ACCEPT_BEACON | NXMAC_ACCEPT_PROBE_RESP)	/* 0x15008688 */
/* no FIF_FCSFAIL/PLCPFAIL: ACCEPT_ERROR_FRAMES (bit 5) hits a fatal fw assert
 * in the single-buffer upload path (0x610d7b60) -- the 0x7ffffffc crash */
#define ZT_SUPPORTED_FILTERS						\
	(FIF_ALLMULTI | FIF_BCN_PRBRESP_PROMISC |			\
	 FIF_CONTROL | FIF_OTHER_BSS | FIF_PSPOLL | FIF_PROBE_REQ)

static u32 zt_rx_filter(unsigned int fif)
{
	u32 f = ZT_RX_FILTER_FIXED;

	if (fif & FIF_ALLMULTI)
		f |= NXMAC_ACCEPT_MULTICAST;
	if (fif & (FIF_BCN_PRBRESP_PROMISC | FIF_OTHER_BSS))
		f |= NXMAC_ACCEPT_OTHER_BSSID;
	/* control frames are almost all addressed to others: they also need
	 * ACCEPT_UNICAST (bit 6) and, for unsolicited BA, ACCEPT_NOT_EXPECTED_BA
	 * (bit 12) -- both in the fw's own monitor filter 0x7fffffde */
	if (fif & FIF_CONTROL)
		f |= NXMAC_ACCEPT_CONTROL | BIT(6) | BIT(12);
	if (fif & FIF_PSPOLL)
		f |= NXMAC_ACCEPT_PS_POLL;
	if (fif & FIF_PROBE_REQ)
		f |= NXMAC_ACCEPT_PROBE_REQ | NXMAC_ACCEPT_ALL_BEACON;
	/* Windows adds BA when the hw advertises AMPDU_AGGREGATION, which the
	 * vendor driver always does; the vendor capture (0x15028688/698) has it. */
	f |= NXMAC_ACCEPT_BA;
	return f;
}

/* ------------------------------------------------------------------ 閸╄櫣顢?*/

static u16 zt_xor16(const u8 *p, size_t len)
{
	u16 cs = 0;
	size_t i;

	for (i = 0; i + 1 < len; i += 2)
		cs ^= (u16)p[i] | ((u16)p[i + 1] << 8);
	return cs;
}

static int zt_send(struct zt_dev *z, u16 type, const u8 *payload, u16 hlen)
{
	int ret, sent = 0;
	u16 total = 8 + hlen;

	if (!READ_ONCE(z->alive))
		return -ENODEV;
	if (total > MAX_FRAME)
		return -EINVAL;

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

/* ------------------------------------------------------------------ 韫囧啳鐑?*/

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
	put_unaligned_le16(0x05C2 >> 10, pl + 2);	/* 心跳的 dest 也是 1（抓包实测） */
	put_unaligned_le16(100, pl + 4);
	put_unaligned_le16(4 + slen, pl + 6);
	put_unaligned_le32(z->hb_seq++, pl + 8);	/* 厂商是递增序号 */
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

/* ------------------------------------------------------------------ IPC 閸涙垝鎶?*/

static int zt_cmd(struct zt_dev *z, u16 id, const u8 *params, u16 plen,
		  int want_cfm, int timeout_ms, u8 *resp, u16 *resp_len)
{
	u8 *msg = z->pl;
	unsigned long end;
	int ret;

	put_unaligned_le16(id, msg + 0);
	/*
	 * dest_id 必须等于消息编号里的 task 字段（id >> 10）。
	 * 抓包实测：MM 段（0x00xx）dest=0，厂商段 0x050e 与心跳 0x05c2 都是 dest=1。
	 * 早期实现把 dest 写死成 0，导致 0x050e 那 4 条配置消息投递给了错误的固件任务。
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

			rl = min_t(u16, rl, (u16)(len - 16));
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
 * M3.2：扫描期间 RX URB 一直在跑，不能再走 zt_recv() 的同步读（会和 URB 抢同一个
 * IN 端点）。这里改为从 URB 填充的 kfifo 里取帧，语义与 zt_recv 相同。
 */
static int zt_kfifo_recv(struct zt_dev *z, u16 *type, int *len, int timeout_ms)
{
	unsigned long end = jiffies + msecs_to_jiffies(timeout_ms);

	while (time_before(jiffies, end)) {
		u8 hdr[2];
		u16 flen;

		if (kfifo_len(&z->rx_fifo) < 2) {
			msleep(2);
			continue;
		}
		if (kfifo_out_peek(&z->rx_fifo, hdr, 2) != 2)
			continue;
		flen = (u16)hdr[0] | ((u16)hdr[1] << 8);
		if (flen < 8 || flen > ZT_RX_MAX_FRAME) {
			unsigned int d = kfifo_out(&z->rx_fifo, hdr, 2);	/* 脏数据，丢弃 */

			(void)d;
			continue;
		}
		if (kfifo_len(&z->rx_fifo) < 2 + flen) {
			msleep(2);
			continue;
		}
		if (kfifo_out(&z->rx_fifo, hdr, 2) != 2)
			continue;
		if (kfifo_out(&z->rx_fifo, z->rx, flen) != flen)
			continue;
		*len = flen;
		*type = get_unaligned_le16(z->rx + 6);
		return 0;
	}
	return -ETIMEDOUT;
}

static int zt_cmd_fifo(struct zt_dev *z, u16 id, const u8 *params, u16 plen,
		       int want_cfm, int timeout_ms)
{
	u8 *msg = z->pl;
	unsigned long end;
	int ret;

	put_unaligned_le16(id, msg + 0);
	put_unaligned_le16(id >> 10, msg + 2);	/* dest = task 字段，见 zt_cmd 注释 */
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

		if (zt_kfifo_recv(z, &type, &len, 50))
			continue;
		if (type != T_IPC || len < 8)
			continue;
		{
			u16 id = get_unaligned_le16(z->rx + 8);
			int k, slot = -1;

			if (id == (u16)want_cfm)
				return 0;
			/* 观测：记录未预期的 IPC 消息 id（TX 确认/错误可能在里面） */
			for (k = 0; k < 4; k++) {
				if (z->unk_ids[k] == id) {
					z->unk_cnt[k]++;
					slot = -2;
					break;
				}
				if (slot < 0 && z->unk_ids[k] == 0)
					slot = k;
			}
			if (slot >= 0) {
				z->unk_ids[slot] = id;
				z->unk_cnt[slot] = 1;
			}
		}
	}
	dev_warn(&z->intf->dev, "scan: timeout waiting for cfm %#06x\n", want_cfm);
	return -ETIMEDOUT;
}

/*
 * 与 zt_cmd_fifo() 相同（运行时 RX URB 在跑，只能从 kfifo 取帧），区别是**把 CFM 的
 * 载荷拷回 resp** —— STA_ADD 的 3 字节结果（sta_idx/pm_state/status）就在这里。
 * 帧布局：z->rx = WLAN 头(8) + lmac_msg{id@8, dest@10, src@12, param_len@14} + 载荷@16。
 */
static int zt_cmd_fifo_resp(struct zt_dev *z, u16 id, const u8 *params, u16 plen,
			    int want_cfm, int timeout_ms, u8 *resp, u16 *resp_len)
{
	u8 *msg = z->pl;
	unsigned long end;
	int ret;

	put_unaligned_le16(id, msg + 0);
	put_unaligned_le16(id >> 10, msg + 2);	/* dest = task 字段，见 zt_cmd 注释 */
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

		if (zt_kfifo_recv(z, &type, &len, 50))
			continue;
		if (type != T_IPC || len < 8)
			continue;
		if (get_unaligned_le16(z->rx + 8) != (u16)want_cfm)
			continue;
		if (resp && resp_len) {
			u16 rl = (len >= 16) ? get_unaligned_le16(z->rx + 14) : 0;

			rl = min_t(u16, rl, (u16)(len - 16));
			if (rl)
				memcpy(resp, z->rx + 16, rl);
			*resp_len = rl;
		}
		return 0;
	}
	dev_warn(&z->intf->dev, "sta: timeout waiting for cfm %#06x\n", want_cfm);
	return -ETIMEDOUT;
}


static int zt_run_init(struct zt_dev *z)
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

	dev_info(&z->intf->dev, "=== IPC init sequence ===\n");

	/* MM_RESET閿涙艾娴愭禒璺哄灠閸氼垰濮╅弮璺哄讲閼冲€熺箷濞屸€冲櫙婢跺洤銈介幒銉︽暪閸涙垝鎶ら敍宀勫櫢鐠?3 濞?*/
	for (i = 0; i < 3; i++) {
		if (!zt_cmd(z, 0x0000, NULL, 0, 0x0001, 3000, NULL, NULL))
			break;
		dev_warn(&z->intf->dev, "MM_RESET no cfm, retry %d/3\n", i + 1);
		msleep(200);
	}
	if (i == 3) {
		dev_err(&z->intf->dev, "firmware not answering MM_RESET\n");
		return -ETIMEDOUT;
	}
	ret = zt_cmd(z, 0x0004, NULL, 0, 0x0005, 3000, NULL, NULL);
	if (ret)
		return ret;

	zt_cmd(z, 0x0102, &zero, 1, 0x0103, 3000, NULL, NULL);
	zt_cmd(z, 0x010a, &zero, 1, 0x010b, 3000, NULL, NULL);
	zt_cmd(z, 0x0112, &zero, 1, -1, 300, NULL, NULL);

	rlen = 0;
	if (!zt_cmd(z, 0x0100, &zero, 1, 0x0101, 3000, resp, &rlen) && rlen >= 7) {
		/* 0x0101 的参数是 { u8 status; u8 mac[6]; }（抓包实测 plen=7）。
		 * 早期版本误把 resp[0..5] 当 MAC，导致 MAC 整体左移一字节、
		 * 末字节被 0 顶掉，vif 也就建在了错误的地址上。 */
		dev_info(&z->intf->dev, "fw 0x0101: status=%u mac=%pM\n",
			 resp[0], resp + 1);
		memcpy(z->mac, resp + 1, 6);
		dev_info(&z->intf->dev, "MAC = %pM\n", z->mac);
	} else {
		eth_random_addr(z->mac);
		dev_warn(&z->intf->dev, "no MAC from fw, using random %pM\n", z->mac);
	}

	dev_info(&z->intf->dev, "MM_START_REQ (rf init, waiting ~6.5s)\n");
	ret = zt_cmd(z, 0x0002, zeros13, sizeof(zeros13), 0x0003, 15000, NULL, NULL);
	if (ret) {
		dev_err(&z->intf->dev, "MM_START_CFM not received\n");
		return ret;
	}
	dev_info(&z->intf->dev, "MM_START_CFM received (firmware up)\n");

	for (i = 0; i < 4; i++)
		zt_cmd(z, 0x050E, five_e[i], sizeof(five_e[i]), -1, 0, NULL, NULL);
	msleep(50);

	zt_cmd(z, 0x0022, &one, 1, 0x0023, 3000, NULL, NULL);
	dev_info(&z->intf->dev, "=== init done, firmware running ===\n");
	return 0;
}

/* ------------------------------------------------------------------ 固件装载 */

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
	dev_info(&z->intf->dev, "  wrote addr=%#010x len=%u (%u blocks) cs=%#06x\n",
		 addr, len, nblk, cs);
	return 0;
}

static int zt_boot(struct zt_dev *z)
{
	const struct firmware *fw, *st = NULL;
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
	dev_info(&z->intf->dev, "firmware: pid=%#06x sections=%u size=%zu\n",
		 get_unaligned_le32(fw->data + 4), count, fw->size);
	if (count > 6 || fw->size < 9 + count * 19) {
		ret = -EINVAL;
		goto out;
	}

	z->pl[0] = SUB_FW_START;
	for (i = 0; i < 3; i++) {
		ret = zt_send(z, T_FW_START, z->pl, 1);
		if (ret)
			goto out;
		if (!zt_wait_fw_ack(z, SUB_FW_READY, 3000)) {
			dev_info(&z->intf->dev, "hello ack: yes (try %d)\n", i + 1);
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
		ret = zt_write_blocks(z, addr, fw->data + foff, len);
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
	dev_info(&z->intf->dev, "RUN (%u sections)\n", run_len);
	ret = zt_send(z, T_FW_WRITE, run, 2 + run_len * 11);
	if (ret)
		goto out;

	/* RUN 状态通知（type=0x0100, id=0x0200）：固件开始 IPC 初始化后会发；不等通知直接发 MM_RESET 会收不到 CFM */
	{
		unsigned long end = jiffies + msecs_to_jiffies(3000);
		u16 type = 0;
		int len = 0;

		while (time_before(jiffies, end)) {
			if (zt_recv(z, &type, &len, 100))
				continue;
			dev_info(&z->intf->dev, "boot notify: type=%#06x len=%d\n", type, len);
			break;
		}
		msleep(50);
	}
out:
	release_firmware(fw);
	return ret;
}

/* ------------------------------------------------------------------ 固件装载层结束 */

/* ------------------------------------------------------------------ TX 数据路径（M3.4） */

/*
 * 调试通道（M3.4）：/dev/zt9612 上的 ioctl ZT_IOC_TXRAW
 * 用户态把"完整的 WLAN 帧"（含 8 字节头、不含补零）交进来，驱动原样发到 tx_ep。
 * 为什么不用 debugfs：本机 Secure Boot 打开时内核处于 lockdown=integrity，
 * lockdown 会拒绝写 debugfs（实测 EPERM），而 ioctl 路径不受影响。
 */
struct zt_txraw_req {
	__u32 len;
	__u32 pad;
	__u64 data;		/* 用户态缓冲区指针 */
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
	ret = usb_bulk_msg(z->udev, usb_sndbulkpipe(z->udev, EP_TX_NUM),
			   buf, (int)req.len, &sent, 1000);
	kfree(buf);
	if (ret) {
		dev_warn(&z->intf->dev, "ioctl tx: bulk OUT 失败 (%d)\n", ret);
		return ret;
	}
	z->tx_frames++;
	return 0;
}

/*
 * 调试通道：/sys/kernel/debug/zt9612/tx_raw
 * 用户态把"完整的 WLAN 帧"（含 8 字节头，不含任何补零）写进来，驱动原样发到 tx_ep。
 * 目的：M3.4 期间可以在不重新编译/加载模块的前提下批量试描述符与时序。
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
	ret = usb_bulk_msg(z->udev, usb_sndbulkpipe(z->udev, EP_TX_NUM),
			   buf, (int)count, &sent, 1000);
	kfree(buf);
	if (ret) {
		dev_warn(&z->intf->dev, "dbg tx: bulk OUT 失败 (%d)\n", ret);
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

static int zt_send_filter(struct zt_dev *z)	/* call with z->lock held */
{
	u8 p[4];

	z->rx_filter = zt_rx_filter(z->fif_last) | z->rx_filter_or;
	put_unaligned_le32(z->rx_filter, p);
	return zt_cmd_fifo(z, 0x000e, p, 4, 0x000f, 1000);
}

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
	dev_info(&z->intf->dev, "rx filter -> %#010x (or %#010x)%s\n", z->rx_filter, v,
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

static struct dentry *zt_dbg_root;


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
	.open = simple_open,
	.read = zt_dbg_hist_read,
	.write = zt_dbg_hist_write,
};


static void zt_v_bcn_work(struct work_struct *w);
/* debug: push one beacon now, as a TBTT indication would */
static ssize_t zt_dbg_bcn_write(struct file *f, const char __user *ub, size_t n, loff_t *pos)
{
	struct zt_dev *z = f->private_data;

	if (READ_ONCE(z->bcn_on))
		schedule_work(&z->bcn_work);
	return n;
}

static const struct file_operations zt_dbg_bcn_fops = {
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
	ret = zt_cmd_fifo_resp(z, id, body, len, (id & 1) ? -1 : (int)id + 1, 1000, resp, &rl);
	mutex_unlock(&z->lock);
	dev_info(&z->intf->dev, "dbg vmsg %#06x %*phN -> %d cfm %*phN\n", id, len, body, ret,
		 min_t(int, rl, 32), resp);
	return n;
}

static const struct file_operations zt_dbg_vmsg_fops = {
	.open = simple_open,
	.write = zt_dbg_vmsg_write,
};

static void zt_dbg_init(struct zt_dev *z)
{
	if (!zt_dbg_root)
		zt_dbg_root = debugfs_create_dir("zt9612", NULL);
	if (IS_ERR_OR_NULL(zt_dbg_root))
		return;
	debugfs_create_file("tx_raw", 0200, zt_dbg_root, z, &zt_dbg_tx_fops);
	debugfs_create_file("rx_filter_or", 0600, zt_dbg_root, z, &zt_dbg_filter_fops);
	debugfs_create_u32("desc_dump", 0600, zt_dbg_root, &z->desc_dump);
	debugfs_create_u32("tbtt_cnt", 0400, zt_dbg_root, &z->tbtt_cnt);
	debugfs_create_u32("rx_multi", 0400, zt_dbg_root, &z->rx_multi);
	debugfs_create_u32("txe_xfers", 0400, zt_dbg_root, &z->txe_xfers);
	debugfs_create_u32("txe_units", 0400, zt_dbg_root, &z->txe_units);
	debugfs_create_u32("txe_multi", 0400, zt_dbg_root, &z->txe_multi);
	debugfs_create_u32("txe_err", 0400, zt_dbg_root, &z->txe_err);
	debugfs_create_u32("bcnloss_cnt", 0400, zt_dbg_root, &z->bcnloss_cnt);
	debugfs_create_u32("rx_bcn_ours", 0400, zt_dbg_root, &z->rx_bcn_ours);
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
	debugfs_create_file("bcn_kick", 0200, zt_dbg_root, z, &zt_dbg_bcn_fops);
	debugfs_create_file("vmsg", 0200, zt_dbg_root, z, &zt_dbg_vmsg_fops);
	debugfs_create_u32("ackrep_cnt", 0400, zt_dbg_root, &z->ackrep_cnt);
	debugfs_create_u32("bcn_cnt", 0400, zt_dbg_root, &z->bcn_cnt);
	debugfs_create_u32("tx_frames", 0400, zt_dbg_root, (u32 *)&z->tx_frames);
	/* r34：TXQ 唤醒链路计数（wake 回调次数 / tx_work 运行次数） */
	debugfs_create_ulong("txq_wakes", 0400, zt_dbg_root, &z->txq_wakes);
	debugfs_create_ulong("txq_works", 0400, zt_dbg_root, &z->txq_works);
	/* C1 观测：EP2-IN 通知通道的计数（低 32 位） */
	debugfs_create_u32("ntf_count", 0400, zt_dbg_root, (u32 *)&z->ntf_count);
	debugfs_create_u32("ntf_bytes", 0400, zt_dbg_root, (u32 *)&z->ntf_bytes);
}


/*
 * 把一条 802.11 帧拼进 TX 传输缓冲：`WLAN` 头 + 28 字节描述符 + 802.11 帧。
 * 其中 WLAN 头的 hlen = 28 + 帧长（抓包实测：111 字节的 probe request → hlen=139）。
 * 第 9 轮教训：漏掉 WLAN 头直接发描述符会让固件断言、设备复位回 ROM 模式。
 *
 * `at` 是**本次传输内的写入偏移**：0 = 第一个单元，>0 = 追加（聚合）。
 * `stride` 是**非末尾单元之间的固定推进量**（厂商实测 1608 字节槽位；0 = 紧凑拼接），
 * `last` 为真表示这是本次传输的最后一个单元（只补到 8 字节对齐）。
 * 本函数**不做 USB 传输**，由调用者（zt_tx_frame / zt_tx_agg_send）决定何时发。
 *
 * 返回写入后的总长度（含补齐），失败返回负值。
 */

/* ================================================================== vendor TX descriptor
 * Metadata the vendor's FUN_140008ec8 gathers into sw_txhdr, carried from .tx to the
 * builder in info->control.rates (unused: HAS_RATE_CONTROL, the firmware does RC).
 */
struct zt_txmeta {
	u8 valid;
	u8 vif, sta, qn;	/* desc +0x08, +0x09, +0x0a low nibble; qn[7:4] beacon queue override */
	u8 fl;			/* sw+0x1f: b0 hw_key, b1 AMPDU, b3 NO_ACK, b6 no-CCK 2.4 */
	u8 icv, hid, tid;
	u32 w18;		/* desc +0x18: 0x003f0000 or PAID/GID << 16 */
};

#define ZT_TXM(skb) ((struct zt_txmeta *)IEEE80211_SKB_CB(skb)->control.rates)
#define ZT_TXM_MAGIC	0xa5	/* control.rates overlaps it: only this value means "ours" */
#define ZT_TXM_OK(skb)	(ZT_TXM(skb)->valid == ZT_TXM_MAGIC)
#define ZT_TXF_HWKEY	BIT(0)
#define ZT_TXF_AMPDU	BIT(1)
#define ZT_TXF_NOACK	BIT(3)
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
MODULE_PARM_DESC(ack_rep, "request firmware ACK reports (0x0211) for non-aggregated mgmt/null frames (default 1)");
static int survey = 1;
module_param(survey, int, 0644);
MODULE_PARM_DESC(survey, "channel survey from the fw 0x020c reports (iw survey dump, hostapd ACS); also returns to the operating channel before SCAN_STATE 0 so the last scanned channel is reported");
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
			if (ack && !mic) return 6;
			if (!ack && mic && data) return 7;
			if (ack && mic && data) return 8;
			if (!ack && mic && !data) return 9;
		} else {
			if (ack && mic && data) return 10;
			if (!ack && mic && !data) return 11;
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
					if (o[0] == 0) { o++; continue; }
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
			if (l4[0] == 8) return 0x15;
			if (l4[0] == 0) return 0x16;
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
	put_unaligned_le32((m->fl & ZT_TXF_NOACK) ? 0 : 0x200, d + 20);
	put_unaligned_le32(m->w18, d + 24);
	{
		static int shown;

		static int shown_hid;

		if (m->hid && shown_hid < 6) {
			shown_hid++;
			pr_info("zt9612 hid desc fc %04x hid %u:\n", fc, m->hid);
			print_hex_dump(KERN_INFO, "zt9612 hid desc: ", DUMP_PREFIX_OFFSET,
				       16, 1, d, TX_DESC_LEN, false);
		}
		if ((fc & 0xfc) == 0x80 && shown < 2) {
			shown++;
			print_hex_dump(KERN_INFO, "zt9612 bcn desc: ", DUMP_PREFIX_OFFSET,
				       16, 1, d, TX_DESC_LEN, false);
		}
	}
}

static int zt_tx_build(struct zt_dev *z, u8 *buf, size_t buf_size, size_t at,
		       const u8 *frame, u16 flen, size_t stride, bool last)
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
				   (z->tx_meta ? ((const struct zt_txmeta *)z->tx_meta)->icv : 0),
				   buf + total + 4);
		put_unaligned_le16(TX_TYPE_DATA, buf + total + 6);
		total += 8 + TX_DESC_LEN + flen;
	}
	{
		size_t gran = 8;

		if (!last && stride) {
			if ((size_t)at + stride > buf_size)
				return -ENOSPC;
			while (total < (size_t)at + stride) {
				if (total >= buf_size)
					return -ENOSPC;
				buf[total++] = 0;
			}
		}
		while (total & (gran - 1)) {
			if (total >= buf_size)
				return -ENOSPC;
			buf[total++] = 0;
		}
	}
	return (int)total;
}

/*
 * 单帧发送路径（管理帧、EAPOL、广播，以及 ampdu_en=0 时的全部帧）：一次 bulk 一个单元。
 */
static int zt_tx_frame(struct zt_dev *z, const u8 *frame, u16 flen)
{
	u8 *buf = z->txd;
	int total, ret, sent = 0;

	if (!READ_ONCE(z->alive) || !z->ep_tx || !buf)
		return -ENODEV;

	total = zt_tx_build(z, buf, z->tx_buf_size, 0, frame, flen, 0, true);
	if (total < 0)
		return total;

	ret = usb_bulk_msg(z->udev, usb_sndbulkpipe(z->udev, EP_TX_NUM),
			   buf, total, &sent, 1000);
	if (ret) {
		dev_warn(&z->intf->dev, "tx: bulk OUT 失败 (%d)\n", ret);
		return ret;
	}
	z->tx_frames++;
	return 0;
}

/* 记录一条设备→主机 IPC 消息 id（观测用：与厂商抓包对比，找缺失的通知） */
static void zt_note_msg(struct zt_dev *z, const u8 *frame, int len)
{
	u16 id;
	int i, slot = -1;

	if (len < 10 || memcmp(frame, "WLAN", 4))
		return;
	if (get_unaligned_le16(frame + 6) != T_IPC)
		return;
	id = get_unaligned_le16(frame + 8);
	z->ipc_hist[((id >> 8) & 7) << 8 | (id & 0xff)]++;	/* fw: task = id >> 8 */
	for (i = 0; i < 16; i++) {
		if (z->seen_ids[i] == id) {
			z->seen_cnt[i]++;
			return;
		}
		if (slot < 0 && z->seen_ids[i] == 0)
			slot = i;
	}
	if (slot >= 0) {
		z->seen_ids[slot] = id;
		z->seen_cnt[slot] = 1;
	}
}

/*
 * M3.2：扫描期间把 RX 数据帧里的 802.11 帧交给 mac80211。
 * RX 帧格式（第 9 轮实测）：WLAN 头 + 每帧描述符 + 802.11 帧；
 *   type=0x0000 → 描述符 48 字节；type=0x0004 → 描述符 52 字节。
 * 在 URB 完成上下文里调用，用 GFP_ATOMIC 并走 ieee80211_rx_irqsafe()。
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
	 * 描述符归一化：type=0x0004 的 52 字节描述符 = 4 字节 00 前缀 +
	 * 与 type=0x0000 的 48 字节逐字节同布局的结构（整体偏移 +4），
	 * 所以丢掉前 4 字节后按同一套偏移读取（re/REPORT_RX_DESC.md §4）。
	 * 一律按 type 判定，不用"前 4 字节是否为 0"来猜。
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
		return;			/* IPC / 事件帧不往 mac80211 送 */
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

	/* 统计：beacon(0x80) 与 probe response(0x50)，用于验证 TX 是否真的发出去了 */
	if (flen >= 24) {
		u16 fc = get_unaligned_le16(payload);

		if ((fc & 0x00fc) == 0x0080) {
			static const u8 oui[4] = { 0x02, 0x00, 0x00, 0x00 };

			z->rx_beacons++;
			if (!memcmp(payload + 10, oui, 4))
				z->rx_bcn_ours++;
		}
		else if ((fc & 0x00fc) == 0x0050)
			z->rx_probe_resp++;
	}

	st = IEEE80211_SKB_RXCB(skb);
	memset(st, 0, sizeof(*st));

	/*
	 * Vendor RX status (FUN_14000b460), statinfo = u32 at descriptor +0x24, HE
	 * mpdu_status: decr_type = bits 5:2, decr_err bit 6, undef_err bit 7, fcs_err bit 8,
	 * frm_successful_rx bit 13. Measured 2026-12-23: CCMP frames arrive decrypted,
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
	 * d 指向归一化（48B 坐标系）描述符，字段语义见 re/REPORT_RX_DESC.md：
	 *   +0x0E  int8 RSSI（dBm，抓包实测 -87~-42，同组内极差 <=2 dB）
	 *   +0x28  band（0 = 2.4 GHz，1 = 5 GHz）
	 *   +0x2A  u16 中心频率 MHz（真实接收信道：切信道后有最长 ~22 ms 延迟）
	 */
	if (READ_ONCE(z->desc_dump)) {
		z->desc_dump--;
		dev_info(&z->intf->dev, "rxd t%u fc %04x len %d sa %pM a1 %pM\n", type,
			 get_unaligned_le16(payload), flen, payload + 10, payload + 4);
		print_hex_dump(KERN_INFO, "rxd ", DUMP_PREFIX_OFFSET, 16, 1, d, 48, false);
	}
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
		int c, n = 0;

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
		rssi = (s8)v[5];
		st->chains = v[1] & 0xf;
		for (c = 0; c < 4; c++)
			if (st->chains & BIT(c)) {
				st->chain_signal[c] = rssi;
				n++;
			}
		if (!n)
			z->rx_rssi_fb++;	/* vendor: "rxvect error!!! nb_chain = 0" */
		st->signal = rssi;
	}

	freq = get_unaligned_le16(d + 0x2A);
	if (freq > 2500)
		z->rx_frames_5g++;
	chan = freq ? ieee80211_get_channel(z->hw->wiphy, freq) : NULL;
	if (chan) {
		z->rx_freq_desc++;
		if (freq != READ_ONCE(z->scan_freq))
			z->rx_freq_ne_scan++;
	} else {
		/* 未注册的频段（例如 5G 尚未加进 wiphy）不能用，退回本次扫描信道，
		 * 否则 mac80211 查不到 channel 会把这一帧丢掉。 */
		z->rx_freq_fb++;
		freq = READ_ONCE(z->scan_freq);
		if (!freq)
			freq = 2412;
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

	/* D9：卸载中（alive=0）不再碰任何缓冲，只回报回收完成 */
	if (!READ_ONCE(z->alive)) {
		if (atomic_dec_and_test(&z->rx_pending))
			complete(&z->rx_done);
		return;
	}
	if (urb->status == 0 && len >= 8 && !memcmp(rxb, "WLAN", 4)) {
		u16 flen = (u16)len;
		u16 ftype = get_unaligned_le16(rxb + 6);

		{	/* diag: bytes past the first unit (hlen + 8)? */
			u16 h0 = get_unaligned_le16(rxb + 4);

			if (len > h0 + 8 + 4) {
				z->rx_multi++;
			}
		}

		/* 观测：统计收到的帧类型（扫描期间才有意义） */
		if (ftype == 0x0000)
			z->rx_type_cnt[0]++;
		else if (ftype == 0x0004)
			z->rx_type_cnt[1]++;
		else if (ftype == 0x0100)
			z->rx_type_cnt[2]++;
		else if (ftype == 0x0300) {
			z->rx_type_cnt[3]++;
		}
		else {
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
		 * RX 注入不能只在扫描期间做：认证/关联/数据帧都要交给 mac80211。
		 * 早期版本用 scan_active 门控，导致扫描之外收到的一切管理帧都被丢掉，
		 * 表现为 iw connect 永远超时。
		 * 但必须用"hw 已 start（netdev up）"门控（mac_started）：接口 down 时
		 * mac80211 的 local->started=0，此时注帧会在 rx.c:5475 打 WARNING。
		 */
		if (READ_ONCE(z->hw) && READ_ONCE(z->mac_started))
			zt_rx_inject(z, rxb, len);
	}
resubmit:
	if (READ_ONCE(z->rx_running) && !usb_submit_urb(urb, GFP_ATOMIC)) {
		return;
	} else {
		/*
		 * D9：停止 RX 时也要唤醒等待者。原实现只在 alive==0 时 complete()，
		 * 于是设备正常但 RX 处于空闲（URB 在途等数据）时，zt_rx_stop() 会白等满
		 * 2 秒并走到"泄漏实例"分支。
		 */
		if (atomic_dec_and_test(&z->rx_pending))
			complete(&z->rx_done);
	}
}

/*
 * RX: the vendor keeps a pool of RX_URB_POOL_CNT = 0x180 read requests
 * (FUN_1400750d0, usb_adapter.c); one MPDU per transfer on this chip. We keep
 * rx_urbs reads in flight (one was a hard ~4.5k frames/s ceiling, 12-23).
 */
static int zt_rx_start(struct zt_dev *z)
{
	int i, n = ZT_RX_URBS;

	z->rx_urb = NULL;
	z->rx_buf = NULL;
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
	z->rx_urb = z->rx_urbs[0];
	z->rx_buf = z->rx_urbs[0]->transfer_buffer;
	return 0;
}

/*
 * D9：停止 RX 时绝不做无界等待。设备挂死时 usb_kill_urb() 会永久阻塞在
 * 在途 URB 上，把卸载/拔出流程（甚至 xhci 内核线程）一起卡住 —— 现场表现
 * 为整机失联、只能硬重启。这里改为：poison（拒绝重投 + 异步 unlink）
 * 之后最多等 2 s 回收；超时就故意不释放，宁可泄漏也不 use-after-free。
 * 返回 0 表示可安全释放，-ETIMEDOUT 表示实例已泄漏（调用者不要再 free）。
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
				 "rx urb 2s 未回收（设备可能已挂死），泄漏该实例以避免 UAF\n");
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
	z->rx_urb = NULL;
	z->rx_buf = NULL;
out:
	return ret;
}

/*
 * EP2-IN 的 6 字节通知通道（re/REPORT_TX_RE.md 的 C1）。
 *
 * 厂商驱动在每一次 EP5-OUT 前后都在读这条通道，本驱动此前完全没有接管它；
 * 同一台机器上厂商上传 95.3 Mbit/s、本驱动 3.65 Mbit/s。假设是"固件要等主机把
 * 完成通知取走才放行下一帧"。这里先把它**持续读起来**并计数，用 ntf_log 看内容，
 * 再看 TX 吞吐是否变化 —— 先验证，不预设结论。
 */
static void zt_ntf_complete(struct urb *urb)
{
	struct zt_dev *z = urb->context;

	if (urb->status == 0 && urb->actual_length) {
		unsigned int n = min_t(unsigned int, urb->actual_length, 8);

		z->ntf_count++;
		z->ntf_bytes += urb->actual_length;
		if (z->ntf_log_left > 0) {
			z->ntf_log_left--;
			dev_info(&z->intf->dev, "ntf: len=%u %*phN left=%lu\n",
				 urb->actual_length, (int)n, z->ntf_buf, z->ntf_log_left);
		}
	}
	if (READ_ONCE(z->ntf_running) && READ_ONCE(z->alive))
		usb_submit_urb(urb, GFP_ATOMIC);
	else
		complete(&z->ntf_done);
}

static int zt_ntf_start(struct zt_dev *z)
{
	if (!z->ep_ntf)
		return 0;
	z->ntf_buf = kmalloc(64, GFP_KERNEL);
	z->ntf_urb = usb_alloc_urb(0, GFP_KERNEL);
	if (!z->ntf_buf || !z->ntf_urb)
		return -ENOMEM;
	if (z->ntf_is_int)
		usb_fill_int_urb(z->ntf_urb, z->udev,
				 usb_rcvintpipe(z->udev, z->ep_ntf),
				 z->ntf_buf, 64, zt_ntf_complete, z,
				 z->ntf_interval ? z->ntf_interval : 1);
	else
		usb_fill_bulk_urb(z->ntf_urb, z->udev,
				  usb_rcvbulkpipe(z->udev, z->ep_ntf),
				  z->ntf_buf, 64, zt_ntf_complete, z);
	z->ntf_log_left = 0;
	WRITE_ONCE(z->ntf_running, true);
	if (usb_submit_urb(z->ntf_urb, GFP_KERNEL)) {
		WRITE_ONCE(z->ntf_running, false);
		return -EIO;
	}
	dev_info(&z->intf->dev, "ntf: EP%u-IN 通知通道已接管（%s, interval=%u）\n",
		 EP_NTF_NUM, z->ntf_is_int ? "interrupt" : "bulk", z->ntf_interval);
	return 0;
}

/* 与 zt_rx_stop 同一套纪律：poison + 有界等待，超时宁可泄漏也不 UAF */
static int zt_ntf_stop(struct zt_dev *z)
{
	if (!z->ntf_urb)
		return 0;
	if (READ_ONCE(z->ntf_running)) {
		WRITE_ONCE(z->ntf_running, false);
		usb_poison_urb(z->ntf_urb);
		if (!wait_for_completion_timeout(&z->ntf_done, msecs_to_jiffies(2000))) {
			dev_warn(&z->intf->dev, "ntf urb 2s 未回收，泄漏该实例\n");
			return -ETIMEDOUT;
		}
	}
	usb_free_urb(z->ntf_urb);
	z->ntf_urb = NULL;
	kfree(z->ntf_buf);
	z->ntf_buf = NULL;
	return 0;
}

/* ------------------------------------------------------------------ /dev/zt9612 */
static int zt_open(struct inode *inode, struct file *file)
{
	struct zt_dev *z = container_of(file->private_data, struct zt_dev, misc);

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
	 * 只等到"完整的一帧"再返回。早期实现只看 kfifo 里有没有 2 字节长度头，
	 * 于是半帧（URB 分片）会让 read() 反复错位、每次都白等 3 秒。
	 */
	end = jiffies + msecs_to_jiffies(3000);
	for (;;) {
		if (kfifo_out_peek(&z->rx_fifo, hdr, 2) == 2) {
			flen = get_unaligned_le16(hdr);
			if (flen > ZT_RX_MAX_FRAME) {	/* 脏数据：丢掉长度头继续 */
				if (kfifo_out(&z->rx_fifo, junk, 2) != 2)
					return -EIO;
				continue;
			}
			if (kfifo_len(&z->rx_fifo) >= (unsigned int)flen + 2)
				break;			/* 完整帧到齐 */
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
		return -EINVAL;			/* 头不消费，调用方可以放大缓冲重试 */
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
	mutex_lock(&z->lock);
	ret = usb_bulk_msg(z->udev, usb_sndbulkpipe(z->udev, z->ep_out),
			   tmp, count, NULL, 2000);
	mutex_unlock(&z->lock);
	kfree(tmp);
	return ret ? ret : count;
}

static int zt_release(struct inode *inode, struct file *file)
{
	return 0;
}

static const struct file_operations zt_fops = {
	.owner = THIS_MODULE,
	.open = zt_open,
	.read = zt_read,
	.write = zt_write,
	.unlocked_ioctl = zt_ioctl,
	.poll = zt_poll,
	.release = zt_release,
	.llseek = noop_llseek,
};


/* ================================================================== mac80211 (M3.1)
 *
 * 注册 wiphy / mac80211 接口 wlan0 与双频 band（M3.1）；TX/RX 数据面留到 M3.2。 */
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
 * preamble on 2/5.5/11, hw_value = rate index; 5 GHz uses the OFDM tail. */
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

static struct ieee80211_supported_band zt_band_2ghz = {
	.band = NL80211_BAND_2GHZ,
	.channels = zt_ch_2ghz,
	.n_channels = ARRAY_SIZE(zt_ch_2ghz),
	.bitrates = zt_rates_2ghz,
	.n_bitrates = ARRAY_SIZE(zt_rates_2ghz),
};

/*
 * M3.6 5GHz：厂商一轮扫描覆盖的标准 20MHz 栅格 25 个信道（re/REPORT_5GHZ.md §1.3/§4.1）。
 * 速率表用纯 OFDM 6..54Mbps —— 依据是厂商 5G probe request 的 Supported Rates IE
 * = 0c 12 18 24 30 48 60 6c（同一份报告 §2.2）；2.4G 那份是 CCK/B + OFDM 混合。
 * DFS/NO_IR 标志不在这里写死：由 cfg80211 按当前监管域标注，扫描只做被动接收即可；
 * 主动探测（scan_probe=1/2）会跳过被标 NO_IR/RADAR 的信道。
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

static struct ieee80211_supported_band zt_band_5ghz = {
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

static struct zt_dev *zt_from_hw(struct ieee80211_hw *hw)
{
	return *(struct zt_dev **)hw->priv;
}

static int zt_mac_start(struct ieee80211_hw *hw)
{
	struct zt_dev *z = zt_from_hw(hw);

	/*
	 * M3.5：hw 已 start 才允许把 RX 帧交给 mac80211。
	 * mac80211 的 ieee80211_rx_list() 里有
	 *     if (!local->in_reconfig && !local->started) WARN(...)
	 * （反汇编 + BTF 定位：rx.c:5475，字段 local->in_reconfig / local->started）
	 * 而 local->started 正是在 drv_start/drv_stop 前后置位/清零的。
	 * 我们原来的 RX 注入常开，接口 down（local->started=0）期间设备仍在送 beacon，
	 * 于是每帧打一条 WARNING（实测 down 期间 6.6 条/秒，NM 活动时爆发、taint 内核）。
	 */
	WRITE_ONCE(z->mac_started, true);
	dev_info(&z->intf->dev, "mac80211: start\n");
	return 0;
}

static void zt_mac_stop(struct ieee80211_hw *hw, bool suspend)
{
	struct zt_dev *z = zt_from_hw(hw);

	{	/* host-id frames whose ACK report will never come now */
		unsigned long fl;
		int k;

		WRITE_ONCE(z->bcn_on, false);
		hrtimer_cancel(&z->bcn_timer);
		cancel_work_sync(&z->bcn_work);
		for (k = 1; k < 32; k++) {
			struct sk_buff *skb;

			spin_lock_irqsave(&z->hid_lock, fl);
			skb = z->hid_skb[k];
			z->hid_skb[k] = NULL;
			spin_unlock_irqrestore(&z->hid_lock, fl);
			if (skb)
				ieee80211_free_txskb(hw, skb);
		}
	}

	WRITE_ONCE(z->mac_started, false);
	dev_info(&z->intf->dev, "mac80211: stop\n");
}

/* nl80211 iftype -> firmware VIF type, as the vendor ztop add_if
 * (usbwifi_ndis650.sys FUN_14001ed2c): IBSS 1, AP 2, MESH 3, MONITOR 4, else STA 0. */
struct zt_vif {
	u8 vif_idx;
	u8 txpower_idx, txpower;	/* MM 0x2c CFM, vendor vif+0x362/0x363 */
	struct ieee80211_tx_queue_params txq[4];	/* vendor vif+0xa98 */
};

struct zt_sta {
	bool valid;
	u8 sta_idx, hw_sta_idx, vif_idx;	/* vendor sta+0x168/0x169/0x16a */
	u16 paid_gid;				/* (paid << 6) | gid, sta+0x16c/0x16e */
	unsigned long ba_tried;			/* TIDs none_tx_status has started BA on */
	u16 ba_ssn[IEEE80211_NUM_TIDS];		/* txq+0x56: ssn saved at TX_START */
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

static int zt_v_sta_rc_update2(struct zt_dev *z, u8 vif, u8 sta_idx, u8 changed, u8 bw, u8 nss);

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
		z->surv_cnt++;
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

	z->rrm_cnt++;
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
	static const u8 bw[4] = { RATE_INFO_BW_20, RATE_INFO_BW_40, RATE_INFO_BW_80, RATE_INFO_BW_160 };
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
				   struct ieee80211_sta *sta, u32 changed)
{
	struct zt_dev *z = zt_from_hw(hw);
	struct zt_sta *zs = zt_sta(sta);

	if (!(changed & (IEEE80211_RC_BW_CHANGED | IEEE80211_RC_NSS_CHANGED)) || !zs->valid)
		return;
	zt_v_sta_rc_update2(z, zt_vif(vif)->vif_idx, zs->sta_idx, (u8)changed,
			    sta->deflink.bandwidth, sta->deflink.rx_nss);
}

static int zt_mac_add_interface(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	struct zt_dev *z = zt_from_hw(hw);
	u8 type = zt_fw_vif_type(vif->type);
	u8 req[8], resp[64];
	u16 rlen = 0;
	int ret = 0;

	dev_info(&z->intf->dev, "mac80211: add_interface type=%d addr=%pM\n",
		 vif->type, vif->addr);
	if (vif->type == NL80211_IFTYPE_STATION)
		vif->driver_flags |= IEEE80211_VIF_BEACON_FILTER;
	if (!READ_ONCE(z->alive))
		return 0;
	mutex_lock(&z->lock);
	if (z->fw_vif_valid && z->fw_vif_type == type) {
		zt_vif(vif)->vif_idx = z->fw_vif_inst;
		goto out;	/* the vendor init's STA VIF serves the station */
	}
	if (z->fw_vif_valid) {
		/* MM_REMOVE_IF_REQ 0x0008 { u8 inst_nbr } (FUN_14001f638) */
		if (zt_cmd_fifo(z, 0x0008, &z->fw_vif_inst, 1, 0x0009, 1000))
			dev_warn(&z->intf->dev, "MM_REMOVE_IF(%u): no CFM\n", z->fw_vif_inst);
		z->fw_vif_valid = false;
	}
	/* MM_ADD_IF_REQ 0x0006 { u8 type; u8 mac[6]; u8 p2p } (packed, ztop path) */
	req[0] = type;
	memcpy(req + 1, vif->addr, 6);
	req[7] = vif->p2p;
	ret = zt_cmd_fifo_resp(z, 0x0006, req, 8, 0x0007, 1000, resp, &rlen);
	if (ret || rlen < 2 || resp[1]) {
		dev_warn(&z->intf->dev, "MM_ADD_IF type %u failed: ret %d rlen %u cfm %*ph\n",
			 type, ret, rlen, min_t(int, rlen, 8), resp);
		ret = -EIO;
		goto out;
	}
	z->fw_vif_type = type;
	z->fw_vif_inst = resp[0];
	z->fw_vif_valid = true;
	zt_vif(vif)->vif_idx = resp[0];
	dev_info(&z->intf->dev, "fw vif: type %u inst %u\n", type, resp[0]);
out:
	mutex_unlock(&z->lock);
	return ret;
}

static void zt_mac_remove_interface(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	struct zt_dev *z = zt_from_hw(hw);

	dev_info(&z->intf->dev, "mac80211: remove_interface\n");
	if (READ_ONCE(z->bcn_vif) == vif) {
		WRITE_ONCE(z->bcn_on, false);
		WRITE_ONCE(z->bcn_vif, NULL);
		hrtimer_cancel(&z->bcn_timer);
		cancel_work_sync(&z->bcn_work);
	}
	if (!READ_ONCE(z->alive))
		return;
	/* rwnx_ops_remove_interface (FUN_140001360): MM_REMOVE_IF(vif_idx) */
	mutex_lock(&z->lock);
	if (z->fw_vif_valid && z->fw_vif_inst == zt_vif(vif)->vif_idx) {
		if (zt_cmd_fifo(z, 0x0008, &z->fw_vif_inst, 1, 0x0009, 1000))
			dev_warn(&z->intf->dev, "MM_REMOVE_IF(%u): no CFM\n", z->fw_vif_inst);
		else
			dev_info(&z->intf->dev, "remove a vif, vif_idx=%u\n", z->fw_vif_inst);
		z->fw_vif_valid = false;
	}
	mutex_unlock(&z->lock);
}

/* 切换信道：厂商格式的 12 字节参数（5 GHz 时首字段为 1）。 */
/*
 * MM_SET_CHANNEL_REQ from a chandef, as the vendor ztop path builds it
 * (usbwifi_ndis650.sys FUN_140004ba8): { u8 band; u8 type (bw2chnl);
 * u16 prim20; u16 center1; u16 center2; u16 flags (NO_IR 1, RADAR 4);
 * s8 tx_power (max_power, <=127); u8 phy_idx }.
 */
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
 * M3.3：把 mac80211 交下来的 skb 提交到 EP5-OUT。
 * 本内核（7.0）要求驱动必须实现 wake_tx_queue（TXQ 路径），而 wake_tx_queue 与 .tx
 * 都可能在软中断上下文里执行、不能直接 usb_bulk_msg()，所以两者都只做登记，
 * 真正的 USB 提交统一在 tx_work（进程上下文，可以睡眠）里做。
 */
/*
 * v0.3 阶段 B：把发送结果告诉 mac80211。
 *
 * 本内核（7.0）里 `ieee80211_tx_status_irqsafe()` 会把 skb 交给 mac80211 处理并释放，
 * 因此**调用它之后不能再自己 free skb**（否则 double free）。
 * 关掉开关时必须自己释放，两条路都要保证 skb 只被释放一次。
 *
 * ack 的取值见 tx_status 参数的说明：只有每 N 帧一次的"乐观探测"标 true，
 * 其余如实标 false。
 */

/* FUN_1400720f8 + FUN_140009658: host id 1..31 for frames needing a firmware confirm */
static u8 zt_v_hid_get(struct zt_dev *z, struct sk_buff *skb)
{
	struct sk_buff *stale = NULL;
	unsigned long fl;
	u8 id = 0;
	int i;

	spin_lock_irqsave(&z->hid_lock, fl);
	for (i = 0; i < 31; i++) {
		u8 k = 1 + (z->hid_next + i) % 31;

		if (z->hid_skb[k] && time_after(jiffies, z->hid_when[k] + 2 * HZ)) {
			stale = z->hid_skb[k];	/* report never came: not acked */
			z->hid_skb[k] = NULL;
		}
		if (!z->hid_skb[k]) {
			z->hid_skb[k] = skb;
			z->hid_when[k] = jiffies;
			z->hid_next = k;
			id = k;
			break;
		}
	}
	spin_unlock_irqrestore(&z->hid_lock, fl);
	if (stale) {
		ieee80211_tx_info_clear_status(IEEE80211_SKB_CB(stale));
		IEEE80211_SKB_CB(stale)->status.rates[0].idx = -1;
		ieee80211_tx_status_irqsafe(z->hw, stale);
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

static void zt_v_status(struct ieee80211_hw *hw, struct sk_buff *skb, bool acked, bool ampdu)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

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
		skb = z->hid_skb[id];
		z->hid_skb[id] = NULL;
		spin_unlock_irqrestore(&z->hid_lock, fl);
		if (skb)
			zt_v_status(z->hw, skb, ack != 0,
				    ZT_TXM(skb)->fl & ZT_TXF_AMPDU);
	}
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
	m.vif = vif ? zt_vif(vif)->vif_idx : z->fw_vif_inst;
	m.sta = (sta && zt_sta(sta)->valid) ? zt_sta(sta)->sta_idx : 0xff;
	m.qn = skb_get_queue_mapping(skb) & 3;		/* VO0 VI1 BE2 BK3 */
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
	m.w18 = (sta && zt_sta(sta)->valid && sta->deflink.vht_cap.vht_supported) ?
		(u32)zt_sta(sta)->paid_gid << 16 : 0x003f0000;
	/* the fw reports host-id frames in 0x0211 unless they go out in an A-MPDU */
	if (!(m.fl & (ZT_TXF_NOACK | ZT_TXF_AMPDU)) && ack_rep &&
	    (((fc & 0x0c) == 0x08 && (fc & 0x40)) ||			/* (QoS) null */
	     ((fc & 0x0c) == 0 && (fc & 0xf0) != 0x40 && (fc & 0xf0) != 0x50)))
		m.hid = zt_v_hid_get(z, skb);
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

		if (m->hid)
			return;		/* MM_ACK_REPORT_IND reports it */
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
			z->tx_path_frames++;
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
	ret = zt_tx_build(z, e->buf, ZT_TXE_BUF, at, skb->data, skb->len, 0, true);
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
	z->tx_path_frames++;
	zt_tx_report_status(z, hw, skb, legacy);
}

static void zt_tx_work(struct work_struct *w)
{
	struct zt_dev *z = container_of(w, struct zt_dev, tx_work);
	struct ieee80211_txq *pend[ZT_MAX_PEND_TXQ];
	unsigned long flags;
	struct sk_buff *skb;
	int n, i;

	for (;;) {
		/* 1) frames queued by .tx */
		while ((skb = skb_dequeue(&z->txq))) {
			z->tx_legacy_frames++;
			zt_tx_one(z, z->hw, skb, true);
		}

		/* 2) the TXQs woken since the last pass, each drained until empty */
		spin_lock_irqsave(&z->txq_lock, flags);
		n = z->txq_n;
		memcpy(pend, z->txq_pend, n * sizeof(pend[0]));
		z->txq_n = 0;
		spin_unlock_irqrestore(&z->txq_lock, flags);
		zt_v_txe_flush_l(z);		/* comp queue drained */
		if (!n)
			return;
		for (i = 0; i < n; i++) {
			/*
			 * mac80211's scheduling loop: schedule_start(ac), next_txq(ac),
			 * tx_dequeue() until empty, return_txq(), ..., schedule_end(ac).
			 */
			u8 ac = pend[i]->ac;
			int rounds = 0;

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
					/* process context: the _ni variant; RCU only around the dequeue */
					rcu_read_lock();
					skb = ieee80211_tx_dequeue_ni(z->hw, txq);
					rcu_read_unlock();
					if (!skb)
						break;
					zt_v_tx_meta(z, txq->sta, skb);
					sent_any = true;
					z->tx_txq_frames++;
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
	int i;

	WRITE_ONCE(z->txq_wakes, z->txq_wakes + 1);	/* r34: 每次回调都计 */
	spin_lock_irqsave(&z->txq_lock, flags);
	for (i = 0; i < z->txq_n; i++) {
		if (z->txq_pend[i] == txq)
			goto out;
	}
	if (z->txq_n < ZT_MAX_PEND_TXQ)
		z->txq_pend[z->txq_n++] = txq;
	else
		z->txq_overflow++;
out:
	spin_unlock_irqrestore(&z->txq_lock, flags);
	schedule_work(&z->tx_work);
}

/* M3.3：mac80211 切信道时同步给固件，认证/关联帧才有正确的射频配置 */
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
		dev_warn(&z->intf->dev, "config: 切到 %u MHz 无 CFM\n", freq);
	else
		dev_info(&z->intf->dev, "config: 信道 -> %u MHz w%d c1 %u\n", freq,
			 hw->conf.chandef.width, hw->conf.chandef.center_freq1);
	mutex_unlock(&z->lock);
idle:
	/* rwnx_ops_config (Windows FUN_140001c20): IEEE80211_CONF_CHANGE_IDLE ->
	 * rwnx_send_set_idle(conf.flags & IEEE80211_CONF_IDLE), after the channel. */
	if (changed & IEEE80211_CONF_CHANGE_IDLE) {
		u8 v = !!(hw->conf.flags & IEEE80211_CONF_IDLE);

		mutex_lock(&z->lock);
		if (zt_cmd_fifo(z, 0x0022, &v, 1, 0x0023, 1000))
			dev_warn(&z->intf->dev, "MM_SET_IDLE(%u): no CFM\n", v);
		else
			dev_info(&z->intf->dev, "config: idle -> %u\n", v);
		mutex_unlock(&z->lock);
	}
	return 0;
}

/*
 * 内核兼容层（6.17 的 op 签名变更）
 *
 * mac80211 在 6.17 给下面这些 op 加了 `int radio_idx` 参数：
 *   config / set_frag_threshold / set_rts_threshold / set_coverage_class /
 *   set_antenna / get_antenna
 * 6.12–6.16 的 `config` 是 `int (*config)(struct ieee80211_hw *hw, u32 changed)`，
 * 6.17 起才是 `(hw, int radio_idx, u32 changed)`。
 * 依据：内核 `include/net/mac80211.h` 的 v6.12 / v6.16 / v6.17 三个 tag 对比
 * （6.12 与 6.16 的 config 完全一致，变更发生在 6.17）。
 *
 * 本驱动只保留 6.17 形态的实现，旧内核上用一层转发适配，这样 dkms.conf 声明的
 * 6.12 编译下限才真正成立。除 config 外本驱动未实现其余几个受影响的 op。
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

/* M3.1：.tx 只登记不发送 —— 帧进 txq，真正的 usb_bulk_msg 在 zt_tx_work() 里做 */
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
	z->rx_filter = zt_rx_filter(*total_flags) | z->rx_filter_or;
	if (READ_ONCE(z->alive)) {
		if (zt_send_filter(z))
			dev_warn(&z->intf->dev, "MM_SET_FILTER %#010x: no CFM\n", z->rx_filter);
		else
			dev_info(&z->intf->dev, "rx filter fif=%#x -> %#010x\n",
				 *total_flags, z->rx_filter);
	}
	mutex_unlock(&z->lock);
}

/* ------------------------------------------------------------------ M3.2 扫描 */

/*
 * 扫描前置序列，逐步照抄厂商抓包（第 9 轮实测的时序）：
 *   SET_IDLE(0) → 0x0104(1) → SET_FILTER(98860215) → SET_FILTER(88860215)
 *   → 0x0104(0) → SET_IDLE(1) → SET_IDLE(0) → 0x0104(1) → SET_FILTER(98860215)
 * 每条都要等到对应 CFM 再发下一条。
 */
static int zt_scan_setup(struct zt_dev *z)
{
	u8 f1[4], f2[4];	/* vendor sequence: scan-promiscuous, then the current filter */
	u8 v;

	put_unaligned_le32(z->rx_filter | NXMAC_ACCEPT_OTHER_BSSID, f1);
	put_unaligned_le32(z->rx_filter, f2);

	v = 0;
	if (zt_cmd_fifo(z, 0x0022, &v, 1, 0x0023, 1000))
		return -EIO;
	v = 1;
	if (zt_cmd_fifo(z, 0x0104, &v, 1, 0x0105, 1000))
		return -EIO;
	if (zt_cmd_fifo(z, 0x000e, f1, 4, 0x000f, 1000))
		return -EIO;
	if (zt_cmd_fifo(z, 0x000e, f2, 4, 0x000f, 1000))
		return -EIO;
	v = 0;
	if (zt_cmd_fifo(z, 0x0104, &v, 1, 0x0105, 1000))
		return -EIO;
	v = 1;
	if (zt_cmd_fifo(z, 0x0022, &v, 1, 0x0023, 1000))
		return -EIO;
	v = 0;
	if (zt_cmd_fifo(z, 0x0022, &v, 1, 0x0023, 1000))
		return -EIO;
	v = 1;
	if (zt_cmd_fifo(z, 0x0104, &v, 1, 0x0105, 1000))
		return -EIO;
	if (zt_cmd_fifo(z, 0x000e, f1, 4, 0x000f, 1000))
		return -EIO;
	return 0;
}

static void zt_scan_work(struct work_struct *w)
{
	struct zt_dev *z = container_of(w, struct zt_dev, scan_work);
	bool aborted = false, done = false;
	u8 chan[12];
	int i;

	mutex_lock(&z->lock);
	if (!READ_ONCE(z->alive)) {
		aborted = true;
		goto out;
	}
	/* RX 注入已改为常开，这些计数会跨扫描累计；不清零就无法用它们判断
	 * "本次扫描有没有收到响应"（曾因此误判为没有发射）。 */
	z->tx_frames = 0;
	z->tx_probes = 0;
	z->scan_probe_skip = 0;
	z->scan_ch_5g = 0;
	z->rx_frames_5g = 0;
	z->rx_beacons = 0;
	z->rx_probe_resp = 0;
	z->rx_freq_desc = 0;
	z->rx_freq_fb = 0;
	z->rx_freq_ne_scan = 0;
	z->rx_rssi_fb = 0;
	memset(z->rx_type_cnt, 0, sizeof(z->rx_type_cnt));
	dev_info(&z->intf->dev, "scan: 开始，%d 个信道\n", z->scan_nfreqs);
	if (zt_scan_setup(z)) {
		dev_warn(&z->intf->dev, "scan: 前置序列失败\n");
		aborted = true;
		goto out;
	}
	WRITE_ONCE(z->scan_active, true);
	for (i = 0; i < z->scan_nfreqs; i++) {
		u16 f = z->scan_freqs[i];

		if (!READ_ONCE(z->alive) || z->scan_aborted) {
			aborted = true;
			break;
		}
		memset(chan, 0, sizeof(chan));
		/*
		 * band 标志必须跟着频段走：厂商抓包里 81/81 条 SET_CHANNEL 都满足
		 * band = (freq > 2500) ? 1 : 0（2484→0、5180→1，见 re/REPORT_5GHZ.md §1.1）。
		 * 这里原先写死 0，等于给 5GHz 信道发"2.4GHz band + 5GHz 频率"这种自相矛盾的
		 * 请求：固件照样回 CFM，却不会真的切过去，于是 5GHz 扫描永远 beacon=0、
		 * 5GHz 关联无从发生（实测 2026-09-27；同一张卡在厂商 Windows 驱动下
		 * 5GHz 可跑 13~18 Mbit/s）。zt_set_channel() 一直是对的，只有扫描循环漏了。
		 */
		put_unaligned_le16(f > 2500 ? 1 : 0, chan + 0);
		put_unaligned_le16(f, chan + 2);
		put_unaligned_le16(f, chan + 4);
		put_unaligned_le16(20, chan + 10);
		WRITE_ONCE(z->scan_freq, f);
		if (f > 2500)
			z->scan_ch_5g++;
		if (zt_cmd_fifo(z, 0x0010, chan, 12, 0x0011, 1000))
			dev_warn(&z->intf->dev, "scan: 切换信道 %u 无 CFM\n", f);
		msleep(20);			/* 让信道先稳定（厂商 SET_CHANNEL→TX 中位 16ms） */
		msleep(ZT_SCAN_DWELL_MS);
	}
	done = !aborted;
	/* back to the operating channel while SCAN_STATE is still 1, so the fw
	 * reports the last scanned channel too (mac80211's own retune comes later) */
	if (survey && READ_ONCE(z->alive) && z->hw && z->hw->conf.chandef.chan)
		zt_set_chandef(z, &z->hw->conf.chandef);
	if (done) {
		u8 v = 1;

		zt_cmd_fifo(z, 0x0022, &v, 1, 0x0023, 1000);	/* 回到 idle */
	}
	if (READ_ONCE(z->alive)) {
		u8 v = 0;	/* vendor sw_scan_complete: 0x0104{0}; fw beacons stop while 1 */

		zt_cmd_fifo(z, 0x0104, &v, 1, 0x0105, 1000);
	}
out:
	WRITE_ONCE(z->scan_active, false);
	WRITE_ONCE(z->scan_freq, 0);
	WRITE_ONCE(z->scan_running, false);
	dev_info(&z->intf->dev,
		 "scan: 结束（%s）tx=%lu probe=%lu(跳过 %lu) beacon=%lu probe-resp=%lu 5G信道=%lu\n",
		 done ? "完成" : "中止", z->tx_frames, z->tx_probes,
		 z->scan_probe_skip, z->rx_beacons, z->rx_probe_resp,
		 z->scan_ch_5g);
	/* v0.3 阶段 B 观测：上报开关状态与计数（关掉时三项都是 0） */
	dev_info(&z->intf->dev,
		 "scan: TX status 上报 tx_status=%d probe=1/%d 已报=%lu 标ACK=%lu 末次ack=%d\n",
		 0, 100, z->tx_status_reports,
		 z->tx_status_ack, z->tx_status_last_ack);
	dev_info(&z->intf->dev,
		 "scan: RX type 0x0000=%lu 0x0004=%lu 0x0100=%lu 0x0300=%lu 其它=%lu(last=%#06x)\n",
		 z->rx_type_cnt[0], z->rx_type_cnt[1], z->rx_type_cnt[2],
		 z->rx_type_cnt[3], z->rx_type_cnt[4], z->last_other_type);
	dev_info(&z->intf->dev,
		 "scan: RX 状态来源 描述符频率=%lu 退回信道=%lu 描述符频率!=扫描信道=%lu RSSI兜底=%lu 5G帧=%lu\n",
		 z->rx_freq_desc, z->rx_freq_fb, z->rx_freq_ne_scan, z->rx_rssi_fb,
		 z->rx_frames_5g);
	dev_info(&z->intf->dev,
		 "scan: 未预期 IPC: %#06x x%lu | %#06x x%lu | %#06x x%lu | %#06x x%lu\n",
		 z->unk_ids[0], z->unk_cnt[0], z->unk_ids[1], z->unk_cnt[1],
		 z->unk_ids[2], z->unk_cnt[2], z->unk_ids[3], z->unk_cnt[3]);
	dev_info(&z->intf->dev,
		 "scan: 设备消息表(1): %#06x x%lu %#06x x%lu %#06x x%lu %#06x x%lu %#06x x%lu %#06x x%lu %#06x x%lu %#06x x%lu\n",
		 z->seen_ids[0], z->seen_cnt[0], z->seen_ids[1], z->seen_cnt[1],
		 z->seen_ids[2], z->seen_cnt[2], z->seen_ids[3], z->seen_cnt[3],
		 z->seen_ids[4], z->seen_cnt[4], z->seen_ids[5], z->seen_cnt[5],
		 z->seen_ids[6], z->seen_cnt[6], z->seen_ids[7], z->seen_cnt[7]);
	dev_info(&z->intf->dev,
		 "scan: 设备消息表(2): %#06x x%lu %#06x x%lu %#06x x%lu %#06x x%lu %#06x x%lu %#06x x%lu %#06x x%lu %#06x x%lu\n",
		 z->seen_ids[8], z->seen_cnt[8], z->seen_ids[9], z->seen_cnt[9],
		 z->seen_ids[10], z->seen_cnt[10], z->seen_ids[11], z->seen_cnt[11],
		 z->seen_ids[12], z->seen_cnt[12], z->seen_ids[13], z->seen_cnt[13],
		 z->seen_ids[14], z->seen_cnt[14], z->seen_ids[15], z->seen_cnt[15]);
	mutex_unlock(&z->lock);

	if (READ_ONCE(z->alive) && z->hw) {
		/* 本内核（7.0）的签名是 cfg80211_scan_info，不是 bool */
		struct cfg80211_scan_info info = { .aborted = aborted };

		ieee80211_scan_completed(z->hw, &info);
	}
}

static int zt_mac_hw_scan(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			  struct ieee80211_scan_request *hw_req)
{
	struct zt_dev *z = zt_from_hw(hw);
	struct cfg80211_scan_request *req = &hw_req->req;
	int i;

	if (READ_ONCE(z->scan_running))
		return -EBUSY;
	if (req->n_channels == 0 || req->n_channels > ZT_MAX_SCAN_CH)
		return -EINVAL;

	mutex_lock(&z->lock);
	for (i = 0; i < req->n_channels; i++)
		z->scan_freqs[i] = req->channels[i]->center_freq;
	z->scan_nfreqs = req->n_channels;
	z->scan_aborted = false;
	WRITE_ONCE(z->scan_running, true);
	mutex_unlock(&z->lock);

	schedule_work(&z->scan_work);
	return 0;
}

static int zt_v_msg(struct zt_dev *z, u16 id, const void *b, u16 len, bool wait,
		    u8 *resp, u16 rmax, u16 *rlen);

/* FUN_14001ee4c MM 0x28 { sta_idx; type 0 TX / 1 RX; tid; le16 bufsz; le16 ssn } -> CFM { status } */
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
	u8 st;
	int ret = 0;

	if (!zs->valid)
		return -EINVAL;
	switch (p->action) {
	case IEEE80211_AMPDU_RX_START:
		mutex_lock(&z->lock);
		if (zt_v_ba_add(z, zs->sta_idx, 1, p->tid, p->buf_size, p->ssn, &st))
			dev_warn(&z->intf->dev, "ba_add rx: send failed\n");
		mutex_unlock(&z->lock);
		z->ba_rx_start++;
		return 0;
	case IEEE80211_AMPDU_RX_STOP:
		z->ba_rx_stop++;
		return 0;
	case IEEE80211_AMPDU_TX_START:
		zs->ba_ssn[p->tid] = p->ssn;
		ieee80211_start_tx_ba_cb_irqsafe(vif, p->sta->addr, p->tid);
		return 0;
	case IEEE80211_AMPDU_TX_STOP_CONT:
	case IEEE80211_AMPDU_TX_STOP_FLUSH:
	case IEEE80211_AMPDU_TX_STOP_FLUSH_CONT:
		mutex_lock(&z->lock);
		if (zt_v_ba_del(z, zs->sta_idx, p->tid, &st) || (st != 2 && st != 3)) {
			dev_warn(&z->intf->dev, "ba_del Status Error %u\n", st);
			ret = -EIO;
		}
		mutex_unlock(&z->lock);
		clear_bit(p->tid, &zs->ba_tried);
		if (p->action != IEEE80211_AMPDU_TX_STOP_FLUSH)
			ieee80211_stop_tx_ba_cb_irqsafe(vif, p->sta->addr, p->tid);
		return ret;
	case IEEE80211_AMPDU_TX_OPERATIONAL:
		mutex_lock(&z->lock);
		ret = zt_v_ba_add(z, zs->sta_idx, 0, p->tid, p->buf_size, zs->ba_ssn[p->tid], &st);
		mutex_unlock(&z->lock);
		dev_info(&z->intf->dev, "ba_add tx: sta %u tid %u bufsz %u ssn %u -> %u\n",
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

	ret = zt_cmd_fifo_resp(z, id, b, len, wait ? id + 1 : -1, 1000, tmp, &rl);
	if (ret) {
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
	}
	return ret;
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

	dev_info(&z->intf->dev, "bss_color: vif %u color %u en %d partial %d\n",
		 vif, color & 0x3f, enabled, partial);

	return zt_v_msg(z, 0x005a, b, 5, true, NULL, 0, NULL);
}

/* FUN_14002021c MM 0x106 { vif; sta_idx; changed; bw; nss; 0 }, non-blocking */
static int zt_v_sta_rc_update(struct zt_dev *z, u8 vif, u8 sta_idx, u8 bw)
{
	u8 b[6] = { vif, sta_idx, 1, bw, 0, 0 };

	return zt_v_msg(z, 0x0106, b, 6, false, NULL, 0, NULL);
}

static int zt_v_sta_rc_update2(struct zt_dev *z, u8 vif, u8 sta_idx, u8 changed, u8 bw, u8 nss)
{
	u8 b[6] = { vif, sta_idx, changed, bw, nss, 0 };

	return zt_v_msg(z, 0x0106, b, 6, false, NULL, 0, NULL);
}

/* FUN_14001fb6c MM 0x1a { u8 vif; u8 ac; u8 uapsd; u32 edca } - the vendor sends its own
 * per-AC words (rwnx_mod_params edca_bk/be/vi/vo, .data 0x1400eb3fc), not mac80211's */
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
 * spp 0; pairwise } -> CFM { status; hw_key_idx } */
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
			case 0x00: p[0x0e] = 0; break;
			case 0x08: p[0x0f] = 0; break;
			case 0x10: p[0x0f] = 1; break;
			case 0x18: p[0x0f] = 4; break;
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
	dev_info(&z->intf->dev, "sta_add %pM aid %u: %*ph\n", sta->addr, sta->aid, 0x30, body);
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
	dev_info(&z->intf->dev, "sta_add: sta_idx %u hw_sta_idx %u\n", r[0], r[1]);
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
	if (vif->type == NL80211_IFTYPE_STATION && z->sta_idx == zs->sta_idx) {
		z->sta_valid = false;
		z->ba_valid = false;
	}
	return ret;
}

/* rwnx_ops_set_tim (FUN_1400037f0) -> MM 0x42 { vif; u16 aid; set }, non-blocking.
 * mac80211 may call set_tim in atomic context, so the message goes from a work. */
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
		if (READ_ONCE(z->alive))
			zt_v_msg(z, 0x0042, b, 4, false, NULL, 0, NULL);
		mutex_unlock(&z->lock);
	}
}

static int zt_v_mac_set_tim(struct ieee80211_hw *hw, struct ieee80211_sta *sta, bool set)
{
	struct zt_dev *z = zt_from_hw(hw);
	struct zt_tim_req t = { .vif = zt_sta(sta)->vif_idx, .set = set, .aid = sta->aid };
	unsigned long fl;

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
	case WLAN_CIPHER_SUITE_WEP40:	cipher = 0; break;
	case WLAN_CIPHER_SUITE_TKIP:	cipher = 1; break;
	case WLAN_CIPHER_SUITE_CCMP:	cipher = 2; break;
	case WLAN_CIPHER_SUITE_WEP104:	cipher = 3; break;
	/* fw KEY_ADD codes (re-fw-mm.md); 4 = SMS4 is a fatal fw assert, 5 = BIP is
	 * refused: both stay in mac80211 software */
	case WLAN_CIPHER_SUITE_GCMP:	cipher = 6; break;
	case WLAN_CIPHER_SUITE_GCMP_256: cipher = 7; break;
	case WLAN_CIPHER_SUITE_CCMP_256: cipher = 8; break;
	default:			return -EOPNOTSUPP;
	}
	/* fatal fw asserts: key index > 3, key > 32 bytes, pairwise sta index > 9 */
	if (key->keyidx > 3 || key->keylen > 32 || (sta && zt_sta(sta)->sta_idx > 9))
		return -EOPNOTSUPP;
	/* FUN_14001c744: device caps +0x15 == 1 (this dongle) keeps WEP/TKIP off the
	 * firmware; the vendor returns 0 there, which in Linux would claim hardware
	 * crypto that is not done, so hand them to mac80211 instead. */
	if (cipher < 4 && cipher != 2)
		return -EOPNOTSUPP;
	if (cipher >= 6 && !hw_gcmp)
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
		 * nothing installed, so mac80211 does it in software */
		dev_info(&z->intf->dev, "key_add: cipher %u status %u, software crypto\n",
			 cipher, cfm[0]);
		return -EOPNOTSUPP;
	}
	key->hw_key_idx = cfm[1];
	key->flags |= IEEE80211_KEY_FLAG_GENERATE_IV;
	dev_info(&z->intf->dev, "key_add: %s idx %u cipher %u sta %d -> hw %u\n",
		 sta ? "pairwise" : "group", key->keyidx, cipher,
		 sta ? zt_sta(sta)->sta_idx : -1, cfm[1]);
	return 0;
}

static void zt_v_tx_beacon(struct zt_dev *z, struct ieee80211_vif *vif);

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
	u8 v = zv->vif_idx;

	dev_info(&z->intf->dev, "bss_info(v): changed=%#llx vif %u type %d\n", changed, v, vif->type);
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
		WRITE_ONCE(z->bcn_vif, info->enable_beacon ? vif : NULL);
		WRITE_ONCE(z->bcn_on, info->enable_beacon);
		z->bcn_int = info->beacon_int;
		zt_v_bcn_arm(z, info->enable_beacon);
	}
	mutex_unlock(&z->lock);
	if (changed & BSS_CHANGED_BEACON)	/* mod_params +0x8b */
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
			zt_v_sta_rc_update(z, v, c.idx[i], bw);
	}
	/* fatal firmware assert on a non-STA vif (CFG_RSSI handler) */
	if ((changed & BSS_CHANGED_CQM) && vif->type == NL80211_IFTYPE_STATION)
		if (zt_v_cfg_rssi(z, v, info->cqm_rssi_thold, info->cqm_rssi_hyst))
			goto out;
	/* mac80211 fills he_bss_color at assoc / AP start without raising
	 * BSS_CHANGED_HE_BSS_COLOR (measured: never seen), so apply it there too;
	 * otherwise MAC reg 0x26b00034 stays 0 (colour unset) */
	if ((changed & BSS_CHANGED_HE_BSS_COLOR) ||
	    (info->he_support && (((changed & BSS_CHANGED_ASSOC) && vif->cfg.assoc) ||
				  ((changed & BSS_CHANGED_BEACON_ENABLED) && info->enable_beacon))))
		zt_v_bss_color(z, v, info->he_bss_color.color, info->he_bss_color.enabled,
			       info->he_bss_color.partial);
out:
	mutex_unlock(&z->lock);
}

/* fw_bcn=0: the host times the beacons and sends them as mgmt frames */
static bool zt_v_bcn_fallback(struct zt_dev *z)
{
	return !fw_bcn;
}

static enum hrtimer_restart zt_v_bcn_timer(struct hrtimer *t)
{
	struct zt_dev *z = container_of(t, struct zt_dev, bcn_timer);
	unsigned int tu = z->bcn_int ? z->bcn_int : 100;

	if (!READ_ONCE(z->bcn_on) || !READ_ONCE(z->alive))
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
	if (zt_v_bcn_fallback(z))
		ZT_TXM(skb)->qn |= 5 << 4;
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
	if (vif->bss_conf.csa_active && ieee80211_beacon_cntdwn_is_complete(vif, 0))
		ieee80211_csa_finish(vif, 0);
}

/* BSS_CHANGED_BEACON with mod_params +0x8b set: push it once (FUN_14006c7cc) */
static void zt_v_tx_beacon(struct zt_dev *z, struct ieee80211_vif *vif)
{
	zt_v_push_beacon(z, vif, false);
}

/* once per beacon interval: host beacon (fw_bcn=0), then the buffered BC/MC */
static void zt_v_bcn_work(struct work_struct *w)
{
	struct zt_dev *z = container_of(w, struct zt_dev, bcn_work);
	struct ieee80211_vif *vif = READ_ONCE(z->bcn_vif);

	if (!READ_ONCE(z->bcn_on) || !vif || !READ_ONCE(z->alive))
		return;
	if (fw_bcn)
		zt_v_bcn_drain(z, vif);
	else
		zt_v_push_beacon(z, vif, true);
}

static const struct ieee80211_ops zt_mac_ops = {
	.start = zt_mac_start,
	.stop = zt_mac_stop,
	.add_interface = zt_mac_add_interface,
	.remove_interface = zt_mac_remove_interface,
	.config = ZT_MAC_CONFIG_OP,
	.tx = zt_mac_tx,
	.configure_filter = zt_mac_configure_filter,
	/* 本内核把 TXQ 路径定为必选：alloc_hw 会检查 wake_tx_queue 是否存在 */
	.wake_tx_queue = zt_mac_wake_tx_queue,
	.bss_info_changed = zt_v_bss_info_changed,
	/* M3.2：被动扫描（只听 beacon），probe request 的 TX 留到 M3.4 */
	.hw_scan = zt_mac_hw_scan,
	.ampdu_action = zt_v_mac_ampdu_action,
	.set_key = zt_v_mac_set_key,
	.sta_add = zt_v_mac_sta_add,
	.sta_remove = zt_v_mac_sta_remove,
	.sta_rc_update = zt_v_mac_sta_rc_update,
	.sta_statistics = zt_v_mac_sta_statistics,
	.get_survey = zt_v_mac_get_survey,
	.set_rts_threshold = zt_v_mac_set_rts,
	.set_tim = zt_v_mac_set_tim,
	.conf_tx = zt_v_mac_conf_tx,
	/* 单信道 STA 场景：用 mac80211 提供的 chanctx 模拟实现 */
	.add_chanctx = ieee80211_emulate_add_chanctx,
	.remove_chanctx = ieee80211_emulate_remove_chanctx,
	.change_chanctx = ieee80211_emulate_change_chanctx,
};

static void zt_mac_register(struct zt_dev *z)
{
	struct ieee80211_hw *hw;
	int ret;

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
	 * 声明 RX RSSI 的单位是 dBm。mac80211 的 ieee80211_bss_info_update() 只在
	 * 该标志存在时才把 rx_status->signal 换算成 mBm 交给 cfg80211，否则
	 * data.signal 恒为 0，cfg80211 就不发 NL80211_BSS_SIGNAL_MBM，
	 * 结果是 iw scan 里完全没有 "signal:" 行（实测过）。
	 */
	ieee80211_hw_set(hw, SIGNAL_DBM);
	/* "ztop_none_rc": firmware LMAC picks the rates */
	ieee80211_hw_set(hw, HAS_RATE_CONTROL);
	/* FUN_140003f60: aggregation always on, 64-subframe windows (descinfo +0xa/+0xe) */
	ieee80211_hw_set(hw, AMPDU_AGGREGATION);
	hw->max_rx_aggregation_subframes = 64;
	hw->max_tx_aggregation_subframes = 64;
	ieee80211_hw_set(hw, WANT_MONITOR_VIF);
	hw->wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION) | BIT(NL80211_IFTYPE_MONITOR);
	hw->wiphy->interface_modes |= BIT(NL80211_IFTYPE_AP);
	hw->wiphy->bands[NL80211_BAND_2GHZ] = &zt_band_2ghz;
	hw->wiphy->bands[NL80211_BAND_5GHZ] = &zt_band_5ghz;
	/* vendor FUN_140003f60 hw flags that do not change the TX skb shape;
	 * TX_AMSDU / TX_FRAG_LIST come with the TX path (2048 B linear buffer) */
	ieee80211_hw_set(hw, SPECTRUM_MGMT);
	ieee80211_hw_set(hw, SUPPORT_FAST_XMIT);
	ieee80211_hw_set(hw, SUPPORTS_HT_CCK_RATES);
	ieee80211_hw_set(hw, SUPPORTS_AMSDU_IN_AMPDU);
	zt_set_caps(&zt_band_2ghz, NL80211_BAND_2GHZ);
	zt_set_caps(&zt_band_5ghz, NL80211_BAND_5GHZ);
	dev_info(&z->intf->dev, "vendor caps: HT40 SGI LDPC STBC GF, VHT80 MCS0-9, HE MCS0-11, %ux%u\n",
		 ZT_TX_NSS, ZT_RX_NSS);
	hw->wiphy->max_scan_ssids = 1;
	hw->queues = 4;
	/*
	 * 接口 MTU 上限。
	 *
	 * 2026-09-26 实测教训（两次反转，记录在此避免重犯）：
	 *   1) 一开以为是"设备只吃 ~1 KB 的帧"导致 TCP 大包停滞，于是把上限设成 900。
	 *      后来查明真正的根因是 RX URB 缓冲只有 1024 字节（已改为 2048），
	 *      修好后 MTU=1500 下下载完全正常，中位数约 4.2 Mbit/s，
	 *      反而比 MTU=900 的约 3.2 Mbit/s 更高。
	 *   2) 上限压到 900 还有一个严重后果：**IPv6 不可用**——IPv6 要求 MTU ≥1280，
	 *      这也是 mac80211 的硬下限，接口拿不到 IPv6 地址。
	 * 结论：不要给这块设备设非标准的 MTU 上限，保持 1500。
	 * ping 在 payload >905 字节时失败是**另一个现象，已于 0.3.2 定案**：那是驱动
	 * TX 侧的 988 字节帧长上限（请求帧被驱动丢掉），见文件头 ZT_TX_BUF_SIZE 注释；
	 * 与 MTU 设置无关，也不影响 TCP 数据面。
	 */
	hw->max_mtu = ZT_MAX_MTU;
	SET_IEEE80211_PERM_ADDR(hw, z->mac);
	/*
	 * D10 修复：必须设置 wiphy 的父设备。否则 wiphy_dev(wiphy) 为 NULL，
	 * userspace 通过 ethtool 取驱动信息时 cfg80211_get_drvinfo() 会空指针崩溃
	 * （实测 NetworkManager 在 wlan0 出现后立即触发，进程带关中断退出，导致整机
	 *  用户态卡死、"能 ping 不能 SSH"）。
	 */
	SET_IEEE80211_DEV(hw, &z->intf->dev);

	ret = ieee80211_register_hw(hw);
	if (ret) {
		dev_err(&z->intf->dev, "mac80211: register_hw failed: %d\n", ret);
		ieee80211_free_hw(hw);
		z->hw = NULL;
		return;
	}
	dev_info(&z->intf->dev, "mac80211 registered (M3.1) - wlan0 should appear\n");
}

static void zt_mac_unregister(struct zt_dev *z)
{
	if (!z->hw)
		return;
	WRITE_ONCE(z->mac_started, false);	/* 注销后不再注帧，避免 race */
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

	dev_info(&intf->dev, "probing %04x:%04x (iface %d)\n",
		 le16_to_cpu(udev->descriptor.idVendor),
		 le16_to_cpu(udev->descriptor.idProduct), alt->desc.bInterfaceNumber);

	z = kzalloc(sizeof(*z), GFP_KERNEL);
	if (!z)
		return -ENOMEM;
	z->udev = udev;
	z->intf = intf;
	z->mac = kmalloc(6, GFP_KERNEL);
	if (!z->mac) {
		kfree(z);
		return -ENOMEM;
	}
	mutex_init(&z->lock);
	z->rx_filter = zt_rx_filter(0);
	init_waitqueue_head(&z->rx_wait);
	init_completion(&z->rx_done);
	init_completion(&z->ntf_done);
	z->alive = true;		/* 从这里开始才允许 USB IO */
	INIT_DELAYED_WORK(&z->hb_work, zt_hb_work);
	INIT_WORK(&z->scan_work, zt_scan_work);
	INIT_WORK(&z->tx_work, zt_tx_work);
	INIT_WORK(&z->ba_work, zt_v_ba_work);
	spin_lock_init(&z->ba_lock);
	INIT_WORK(&z->tim_work, zt_v_tim_work);
	spin_lock_init(&z->tim_lock);
	spin_lock_init(&z->surv_lock);
	INIT_WORK(&z->bcn_work, zt_v_bcn_work);
	hrtimer_init(&z->bcn_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	z->bcn_timer.function = zt_v_bcn_timer;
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
		/* M3.4：EP5-OUT 是数据发送端点（抓包实测） */
		if (usb_endpoint_num(ep) == EP_TX_NUM && usb_endpoint_dir_out(ep) &&
		    usb_endpoint_is_bulk_out(ep))
			z->ep_tx = ep->bEndpointAddress;
		/* C1：EP2-IN 的通知通道（厂商 TX 期间一直在读） */
		if (usb_endpoint_num(ep) == EP_NTF_NUM && usb_endpoint_dir_in(ep)) {
			z->ep_ntf = ep->bEndpointAddress;
			z->ntf_is_int = usb_endpoint_xfer_int(ep);
			z->ntf_interval = ep->bInterval;
		}
		dev_info(&intf->dev, "  ep %#04x %s\n", ep->bEndpointAddress,
			 usb_endpoint_dir_in(ep) ? "IN" : "OUT");
	}
	if (!z->ep_out || !z->ep_in) {
		ret = -ENODEV;
		goto err;
	}
	if (!z->ep_tx)
		dev_warn(&intf->dev, "未找到 EP%u-OUT，TX 数据路径不可用\n", EP_TX_NUM);

	z->tx_buf_size = ZT_TX_BUF_SIZE;
	z->tx = kmalloc(z->tx_buf_size, GFP_KERNEL);
	z->pl = kmalloc(MAX_PAYLOAD, GFP_KERNEL);
	z->rx = kmalloc(ZT_RX_BUF_SIZE, GFP_KERNEL);
	z->txd = kmalloc(z->tx_buf_size, GFP_KERNEL);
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
	if (zt_ntf_start(z))
		dev_warn(&intf->dev, "EP%u-IN 通知通道启动失败（继续，但 TX 吞吐可能受影响）\n",
			 EP_NTF_NUM);
	schedule_delayed_work(&z->hb_work, msecs_to_jiffies(HB_INTERVAL_MS));

	z->misc.minor = MISC_DYNAMIC_MINOR;
	z->misc.name = "zt9612";
	z->misc.fops = &zt_fops;
	z->misc.mode = 0660;
	ret = misc_register(&z->misc);
	if (ret)
		dev_warn(&intf->dev, "misc_register failed: %d\n", ret);
	else
		z->misc_ok = true;

	dev_info(&intf->dev, "M1+M2 done: firmware running, /dev/zt9612 %s\n",
		 z->misc_ok ? "ready" : "unavailable");

	zt_dbg_init(z);
	zt_mac_register(z);
	return 0;

err_kfifo:
	usb_set_intfdata(intf, NULL);
	WRITE_ONCE(z->alive, false);
	z->scan_aborted = true;
	cancel_work_sync(&z->scan_work);
	cancel_delayed_work_sync(&z->hb_work);
	zt_ntf_stop(z);
	if (zt_rx_stop(z))		/* 泄漏实例，避免 use-after-free */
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

	/* 顺序很重要（D9）：
	 * 1) 先置 alive=0 —— 此后 zt_send/zt_recv/heartbeat 一律不再发起 USB IO；
	 * 2) 停后台工作；
	 * 3) 撤掉用户态与 mac80211 入口；
	 * 4) 回收 RX URB（有界等待，见 zt_rx_stop）。
	 */
	WRITE_ONCE(z->alive, false);
	z->scan_aborted = true;
	cancel_work_sync(&z->scan_work);	/* 扫描可能正在切信道，先等它退出 */
	if (z->txe)
		wake_up_all(&z->txe_wait);	/* zt_v_txe_get sees !alive */
	cancel_work_sync(&z->tx_work);		/* 在途 TX 提交也要收尾 */
	zt_v_txe_kill(z);
	cancel_work_sync(&z->ba_work);
	skb_queue_purge(&z->txq);
	spin_lock_irq(&z->txq_lock);
	z->txq_n = 0;
	spin_unlock_irq(&z->txq_lock);
	cancel_delayed_work_sync(&z->hb_work);
	wake_up_interruptible_all(&z->rx_wait);	/* 唤醒阻塞中的 read() */

	if (z->misc_ok) {
		misc_deregister(&z->misc);
		z->misc_ok = false;
	}
	if (zt_dbg_root) {
		debugfs_remove_recursive(zt_dbg_root);
		zt_dbg_root = NULL;
	}
	zt_mac_unregister(z);

	zt_ntf_stop(z);		/* 通知通道：同样有界等待 */
	if (zt_rx_stop(z)) {
		dev_warn(&intf->dev, "disconnected (teardown incomplete, instance leaked)\n");
		return;
	}
	kfifo_free(&z->rx_fifo);
	zt_v_txe_free(z);
	kfree(z->tx);
	kfree(z->txd);
	kfree(z->pl);
	kfree(z->rx);
	kfree(z->mac);
	kfree(z);
	dev_info(&intf->dev, "disconnected\n");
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
MODULE_DESCRIPTION("ZT9612U (ZTOP/ACEV100) USB WiFi driver - mac80211 station: 2.4/5 GHz scan, connect, WPA2");
MODULE_VERSION("0.3.2");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE("zt9612_fw.bin");
MODULE_FIRMWARE("zt9612_settings.bin");
