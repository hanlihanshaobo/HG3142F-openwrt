/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Native Taurus PON data model and submodule interface.
 *
 * Only what a different translation unit of this module needs lives here:
 * the mode enumeration, the per-device state and the prototypes shared by the
 * core, the EPON stack and the ITU stack.
 */
#ifndef RTL9617C_PON_H
#define RTL9617C_PON_H
#include <linux/device.h>
#include <linux/bitmap.h>
#include <linux/gpio/consumer.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/u64_stats_sync.h>
#include <linux/workqueue.h>
#include "rtl9617c_io.h"
#include "rtl9617c_itu.h"
#include "rtl9617c_ni.h"

/* NI destination LDPID of business traffic: 32 + llid (see ni_fe_add_port). */
#define RTL_NI_HDR_DATA_LDPID_BASE	32

enum rtl_pon_mode {
	RTL_PON_EPON_1G,
	RTL_PON_EPON_D10G,
	RTL_PON_EPON_BI10G,
	RTL_PON_GPON,
	RTL_PON_XGPON,
	RTL_PON_XGSPON,
	RTL_PON_MODE_COUNT,
};

struct rtl_pon_mode_configuration {
	const char *name;
	const char *profile;
	unsigned int sds_mode;
	unsigned int burst_page;
	unsigned int epon_onu_mode;
};

struct rtl_mpcp_backoff {
	unsigned long until;
	unsigned int active, nacks, register_flag;
};

struct rtl_mpcp_io {
	void *context;
	unsigned int (*read)(void *context, unsigned int reg);
	void (*write)(void *context, unsigned int reg, unsigned int value);
};

/* Stock aal_xgpon_backup_puc/restore_puc and the actual AAL setters. */

struct rtl_xgtc_puc_saved {
	unsigned int ni_enable, mac, burst, laser, to1, to2;
	unsigned int control[5], limit_select[16], limit[3], valid[8];
	unsigned int pvt[32][5], cir[256][2], pir[256][2], backpressure[192];
};

struct rtl_xgpon_omcc_aes {
	bool encrypted, valid, was_ready, pending_toggle;
	u8 retries;
	int error;
	unsigned long retry_at;
};

struct rtl_itu_path_state {
	struct rcu_head rcu;
	struct rtl_itu_paths paths;
};

struct sock;
struct platform_device;

enum rtl_gpon_drain_phase {
	RTL_GPON_DRAIN_IDLE, RTL_GPON_DRAIN_INVALIDATE, RTL_GPON_DRAIN_PORT, RTL_GPON_DRAIN_ALLOC,
	RTL_GPON_DRAIN_PROBE, RTL_GPON_DRAIN_PROBE_WAIT, RTL_GPON_DRAIN_QUEUE,
	RTL_GPON_DRAIN_MAP, RTL_GPON_DRAIN_GTC, RTL_GPON_DRAIN_FLUSH,
	RTL_GPON_DRAIN_FLUSH_WAIT, RTL_GPON_DRAIN_RESTORE, RTL_GPON_DRAIN_PORT_RESTORE,
	RTL_GPON_DRAIN_RESET, RTL_GPON_DRAIN_OMCC,
};

struct rtl_gpon_drain {
	enum rtl_gpon_drain_phase phase;
	unsigned int port, queue;
	u8 probe_mask;
	u8 flush_retries;
	u32 config, drop, gtc, valid[8], pvt[5], limit;
	u32 bytes[8], packets[8], alloc_word;
	u16 alloc_id;
	bool alloc_saved;
};

struct rtl9617c_pon {
	struct device *dev;
	struct device *ni_dev;
	struct device *bosa_dev;
	char factory_serial_number[17];
	char factory_vendor_id[17];
	char factory_oam_model[17];
	char factory_equipment_id[33];
	char factory_hardware_version[33];
	char factory_software_version[33];
	char factory_omcc_version[17];
	struct gpio_desc *tx_disable;
	struct regmap *glb;
	u32 control_off;
	void __iomem *control;
	void __iomem *mac;
	void __iomem *epon_control;
	void __iomem *gpon_control;
	void __iomem *serdes_init;
	void __iomem *optical_control;
	void __iomem *optical_status;
	void __iomem *optical_irq;
	void __iomem *top_irq;
	struct mutex lock;
	/* Control and recovery transactions precede the state lock. Synchronous
	 * recovery-work cancellation runs without either lock held. */
	struct mutex control_lock;
	struct delayed_work serdes_work;
	struct delayed_work mpcp_work;
	struct delayed_work epon_tx_work;
	struct delayed_work epon_holdover_work;
	struct delayed_work gpon_recovery_work;
	bool gpon_recover;
	u8 gpon_recovery_retries;
	struct rtl_gpon_drain gpon_drain;
	struct delayed_work xgpon_recovery_work;
	struct delayed_work xgpon_health_work;
	bool xgpon_recover, xgpon_auto_recover;
	bool xgpon_watchdog_armed, xgpon_restore_pending;
	u8 xgpon_watchdog_busy;
	bool xgpon_rogue_pending;
	u32 xgpon_rogue_last_ms, xgpon_rogue_count[2];
	unsigned long xgpon_health_at, xgpon_restore_at;
	u32 xgpon_health_state, xgpon_health_grants, xgpon_health_matches, xgpon_health_no_grants;
	u64 xgpon_mac_resets, xgpon_health_fec, xgpon_health_sn;
	u32 xgpon_reset_reason;
	/* OMCI-owned allocations survive hardware resets, like stock tmp_alloc_id_cfg. */
	u32 xgpon_restore_tcont[32];
	void __iomem *dying_gasp;
	int dying_gasp_irq, dying_gasp_error;
	bool dying_gasp_registered, dying_gasp_sent;
	spinlock_t dying_gasp_lock;
	struct sk_buff *dying_gasp_packet;
	u8 dying_gasp_prefix[16];
	u64 dying_gasp_tx;
	/* 0 idle, 1 capture PUC, 2 flush/reset, 3 restore saved PUC. */
	u8 xgpon_recovery_phase;
	u8 xgpon_recovery_retries;
	u8 xgpon_auto_recover_retries;
	struct rtl_xgtc_puc_saved xgpon_puc_saved;
	enum rtl_pon_mode mode;
	u8 uni_ports[4];
	unsigned int burst_polarity;
	unsigned int los_invert;
	unsigned int profile_rows;
	bool serdes_configured;
	bool gearbox_ready;
	u32 serdes_status;
	int serdes_error;
	int sync_result;
	bool rx_synced;
	bool mac_prepared;
	int mac_error;
	u8 onu_mac[6];
	u8 factory_mac[6];
	unsigned int llid_count;
	bool mpcp_configured;
	bool mpcp_enabled;
	u32 epon_crypto_llids;
	int epon_crypto_error;
	u64 epon_epoch;
	u64 epon_llid_epoch[32];
	unsigned long epon_health_at;
	u32 epon_sync_failures;
	u64 epon_rx_resets, epon_link_events;
	unsigned long long epon_mib_total[42];
	u64 epon_mib_generation;
	struct delayed_work mib_work;
	struct u64_stats_sync mib_syncp;
	struct rtnl_link_stats64 mib_stats;
	struct rtnl_link_stats64 mib_base;
	struct rtnl_link_stats64 mib_raw_base;
	u64 mib_gen;
	enum rtl_pon_mode mib_mode;
	bool mib_valid;
	u16 epon_tx_action;
	unsigned long epon_tx_until;
	int epon_tx_error;
	u32 epon_holdover_enabled, epon_holdover_pending, epon_holdover_active;
	u16 epon_holdover_ms[32];
	unsigned long epon_holdover_start[32];
	int epon_holdover_error;
	u32 epon_llid_cleanup;
	int epon_llid_cleanup_error;
	u8 epon_sla[8][88], epon_sla_length[8];
	bool pdc_configured;
	int pdc_error;
	unsigned long pdc_retry_at;
	bool puc_configured;
	int puc_error;
	bool puc_agr_en;
	u32 puc_agr_kbps;
	u32 tbf_handle;
	int tbf_ifindex;
	struct rtl9617c_ni_endpoint oam_endpoint;
	struct sock *oam_netlink;
	struct net_device __rcu *oam_devices[32];
	struct net_device __rcu *data_devices[32];
	u8 pdc_source[64];
	bool traffic_enabled;
	unsigned int last_oam_llid;
	unsigned int last_oam_source;
	u32 registered;
	u32 waiting;
	u32 registration_attempts;
	u32 registration_events;
	u32 register_frames;
	u32 mpcp_irq_count;
	u32 last_mpcp_irq;
	u32 optical_irq_count;
	u32 last_optical_irq;
	int mpcp_irq;
	struct rtl_mpcp_backoff backoff;
	u64 ploam_rx, ploam_tx, ploam_mic_errors;
	u8 gpon_serial[8], gpon_password[10];
	bool gpon_identity_configured;
	bool gpon_enabled, gpon_omcc_ready, gpon_ds_fec;
	u8 gpon_last_state, gpon_omcc_onu_id;
	u16 gpon_omcc_gem;
	u64 gpon_irq_count, gpon_key_switches;
	u32 gpon_last_irq;
	int gpon_activation_error;
	struct net_device *omci_device;
	u8 xgpon_pending_ploam[48];
	u8 xgpon_serial[8], xgpon_registration[36];
	bool xgpon_identity_configured;
	u32 xgpon_pending_status;
	bool xgpon_pending_valid;
	bool xgpon_enabled, xgpon_omcc_ready, xgpon_key_ready;
	struct rtl_xgpon_omcc_aes xgpon_aes;
	u8 xgpon_last_state, xgpon_tag[8];
	u16 xgpon_omcc_id;
	u32 xgpon_last_irq;
	u32 xgpon_last_transitions;
	u64 xgpon_deactivations;
	u64 xgpon_irq_count;
	int xgpon_activation_error;
	struct crypto_shash *omci_cmac, *omci_kdf;
	spinlock_t omci_key_lock;
	u8 xgpon_kek[16], xgpon_ploam_ik[16], xgpon_encrypted_key[2][16], xgpon_key_name[2][16];
	u8 xgpon_key_valid, xgpon_key_state, xgpon_active_key;
	u8 omci_master_key[16];
	bool omci_master_key_valid;
	u64 xgpon_key_reports, xgpon_key_tk4, xgpon_key_tk5;
	struct rtl_itu_path_state __rcu *itu_paths;
	void *itu_upload;
	size_t itu_upload_size, itu_upload_received;
	u64 itu_upload_epoch;
	bool itu_paths_ready;
	int itu_paths_error;
	u64 itu_path_epoch;
	u64 itu_line_epoch;
	u16 itu_alloc_ids[32];
	u32 itu_alloc_valid;
	DECLARE_BITMAP(itu_gpon_gems, 4096);
};

static inline int rtl_pon_mode_is_epon(enum rtl_pon_mode mode)
{
	return mode <= RTL_PON_EPON_BI10G;
}

void rtl_pon_update(void __iomem *reg, u32 mask, u32 value);
int rtl_pon_serdes_restart_locked(struct rtl9617c_pon *pon);
int rtl_pon_serdes_configure(struct rtl9617c_pon *pon, enum rtl_pon_mode mode);
void rtl_pon_serdes_init_work(struct rtl9617c_pon *pon);
void rtl_pon_serdes_stop_work(struct rtl9617c_pon *pon);
const char *rtl_pon_mode_name(enum rtl_pon_mode mode);
extern const struct rtl_pon_mode_configuration rtl_pon_modes[];
ssize_t rtl_pon_serdes_state(struct rtl9617c_pon *pon, char *buf);
ssize_t rtl_pon_serdes_registers(struct rtl9617c_pon *pon, char *buf);
int rtl_pon_epon_prepare(struct rtl9617c_pon *pon);
ssize_t rtl_pon_epon_state(struct rtl9617c_pon *pon, char *buf);
ssize_t rtl_pon_itu_state(struct rtl9617c_pon *pon, char *buf);
ssize_t rtl_pon_gpon_identity(struct rtl9617c_pon *pon, const char *buf, size_t count);
int rtl_pon_gpon_prepare_locked(struct rtl9617c_pon *pon);
ssize_t rtl_pon_xgpon_identity(struct rtl9617c_pon *pon, const char *buf, size_t count);
int rtl_pon_xgpon_prepare_locked(struct rtl9617c_pon *pon);
int rtl_pon_xgpon_activation_locked(struct rtl9617c_pon *pon, bool enable);
void rtl_pon_xgpon_stop_locked(struct rtl9617c_pon *pon);
void rtl_pon_xgpon_irq(struct rtl9617c_pon *pon);
int rtl_xgpon_update_omcc_aes(struct rtl9617c_pon *pon, const struct rtl_dq_io *io,
			      bool toggle);
void rtl_pon_xgpon_recovery(struct work_struct *work);
void rtl_pon_xgpon_health(struct work_struct *work);
void rtl_pon_xgpon_optical_irq(struct rtl9617c_pon *pon, u32 events);
int rtl_pon_xgpon_omci_key(struct rtl9617c_pon *pon, const u8 tag[8]);
int rtl_pon_xgpon_ack_update(struct rtl9617c_pon *pon);
void rtl_pon_xgpon_key_irq(struct rtl9617c_pon *pon, u32 interrupts, u32 control);
ssize_t rtl_pon_omci_master_key(struct rtl9617c_pon *pon, const char *buf, size_t count);
ssize_t rtl_pon_omci_broadcast_key(struct rtl9617c_pon *pon, const char *buf, size_t count);
ssize_t rtl_pon_itu_paths_write(struct rtl9617c_pon *pon, const char *buf, size_t count, u64 session);
ssize_t rtl_pon_itu_paths_upload(struct rtl9617c_pon *pon, const char *buf, loff_t offset, size_t count);
ssize_t rtl_pon_itu_paths_state(struct rtl9617c_pon *pon, char *buf);
void rtl_pon_itu_carrier(struct rtl9617c_pon *pon);
int rtl_pon_itu_paths_invalidate(struct rtl9617c_pon *pon, enum rtl_pon_mode mode);
void rtl_pon_itu_paths_remove(struct rtl9617c_pon *pon);
netdev_tx_t rtl_pon_itu_data_transmit(struct rtl9617c_pon *pon, struct sk_buff *skb, struct net_device *dev);
bool rtl_pon_itu_evto_unsupported(struct rtl9617c_pon *pon,
				  struct net_device *dev,
				  struct sk_buff *skb);
void rtl_pon_itu_data_receive(struct rtl9617c_pon *pon, struct napi_struct *napi,
	struct sk_buff *skb, unsigned int source);
int rtl_pon_gpon_activation_locked(struct rtl9617c_pon *pon, bool enable);
void rtl_pon_gpon_stop_locked(struct rtl9617c_pon *pon);
void rtl_pon_gpon_irq(struct rtl9617c_pon *pon);
void rtl_pon_gpon_recovery(struct work_struct *work);
int rtl_pon_omci_init(struct rtl9617c_pon *pon);
void rtl_pon_omci_remove(struct rtl9617c_pon *pon);
int rtl_pon_dying_gasp_init(struct rtl9617c_pon *pon, struct platform_device *pdev);
void rtl_pon_dying_gasp_prepare(struct rtl9617c_pon *pon);
void rtl_pon_dying_gasp_stop(struct rtl9617c_pon *pon);
void rtl_pon_omci_receive(struct rtl9617c_pon *pon, struct napi_struct *napi,
			  struct sk_buff *skb, unsigned int source);
ssize_t rtl_pon_ploam_receive(struct rtl9617c_pon *pon, char *buf, size_t count);
ssize_t rtl_pon_ploam_transmit(struct rtl9617c_pon *pon, const char *buf, size_t count,
			     bool default_key);
int rtl_pon_epon_traffic(struct rtl9617c_pon *pon, bool enable);
int rtl_pon_mpcp_init(struct rtl9617c_pon *pon, int irq);
int rtl_pon_mpcp_stop(struct rtl9617c_pon *pon);
int rtl_pon_mpcp_configure(struct rtl9617c_pon *pon);
ssize_t rtl_pon_mpcp_state(struct rtl9617c_pon *pon, char *buf);
ssize_t rtl_pon_llid_table(struct rtl9617c_pon *pon, char *buf);
int rtl_pon_llid_update(struct rtl9617c_pon *pon, bool add, unsigned int index,
			 unsigned int mac, u16 llid, bool multicast);
int rtl_pon_pdc_configure(struct rtl9617c_pon *pon);
int rtl_pon_pdc_refresh(struct rtl9617c_pon *pon);
ssize_t rtl_pon_pdc_state(struct rtl9617c_pon *pon, char *buf);
int rtl_pon_puc_configure(struct rtl9617c_pon *pon);
int rtl_puc_itu_configure(struct rtl9617c_pon *pon, const struct rtl_dq_io *io);
ssize_t rtl_pon_puc_state(struct rtl9617c_pon *pon, char *buf);
int rtl_pon_oam_init(struct rtl9617c_pon *pon);
void rtl_pon_oam_remove(struct rtl9617c_pon *pon);
void rtl_pon_oam_carrier(struct rtl9617c_pon *pon);
int rtl_pon_oam_resize(struct rtl9617c_pon *pon, unsigned int count);
void rtl_pon_oam_address(struct rtl9617c_pon *pon);
void rtl_pon_data_address(struct rtl9617c_pon *pon);

/* Internal control steps: caller owns control_lock, never acquire it again. */
int rtl_pon_stop_locked(struct rtl9617c_pon *pon);
int rtl_pon_serdes_configure_locked(struct rtl9617c_pon *pon, enum rtl_pon_mode mode);
int rtl_pon_epon_prepare_locked(struct rtl9617c_pon *pon);
int rtl_pon_epon_traffic_locked(struct rtl9617c_pon *pon, bool enable);
int rtl_pon_epon_key(struct rtl9617c_pon *pon, const u8 *data, size_t count);
int rtl_pon_epon_crypto_forget(struct rtl9617c_pon *pon, u32 lost);
int rtl_pon_epon_pm(struct rtl9617c_pon *pon, unsigned long long counters[37]);
void rtl_pon_epon_tx_init(struct rtl9617c_pon *pon);
int rtl_pon_epon_tx_control(struct rtl9617c_pon *pon, const u8 *data, size_t count);
int rtl_pon_epon_holdover_set(struct rtl9617c_pon *pon, const u8 *data, size_t count);
int rtl_pon_epon_sla_set(struct rtl9617c_pon *pon, const u8 *data, size_t count);
int rtl_pon_mpcp_stop_locked(struct rtl9617c_pon *pon);
int rtl_pon_mpcp_configure_locked(struct rtl9617c_pon *pon);
int rtl_pon_pdc_configure_locked(struct rtl9617c_pon *pon);
int rtl_pon_puc_configure_locked(struct rtl9617c_pon *pon);
int __rtl_pon_pdc_configure(struct rtl9617c_pon *pon);
int __rtl_pon_puc_configure(struct rtl9617c_pon *pon);

/* Shared by more than one subdirectory, so no longer a header helper. */
int rtl_itu_puc_tcont_weights(const struct rtl_dq_io *io, unsigned int index,
			      unsigned int enabled, const unsigned char weights[8]);
int rtl_itu_puc_schedule(const struct rtl_dq_io *io, unsigned int index,
			 unsigned int enabled, const unsigned char weights[8]);
int rtl_pon_queue_backpressure(const struct rtl_dq_io *io);
unsigned int rtl_omci_receive_offset(const unsigned char *data, unsigned int length);
int rtl_pon_epon_sla_set(struct rtl9617c_pon *pon, const u8 *data, size_t count);
int rtl_pon_pm_counters_read(struct rtl9617c_pon *pon, unsigned int port, char *buf);

#endif
