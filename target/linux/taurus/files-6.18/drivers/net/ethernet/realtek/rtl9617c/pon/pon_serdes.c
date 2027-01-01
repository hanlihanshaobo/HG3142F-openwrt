// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Native PON SerDes initialization for Taurus EPON and ITU modes.
 * Sequence: Cortina-Access 2015 GPL-2.0+ aal_psds.c, checked against
 * Stock V1.0.5 ca-ne.ko aal_psds_{init,out_of_reset} machine code.
 * Register parameter firmware is generated from this device's stock tables.
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/unaligned.h>
#include "pon/pon.h"
#include "pon/pon_priv.h"
#include "rtl9617c_bosa.h"
#define PSDS_MODE 0xa02c
#define PSDS_STATUS 0xa060
#define PSDS_GBOX 0xa064
#define PSDS_ACCESS 0xa0cc
#define PSDS_DATAIN 0xa0d0
#define PSDS_DATAOUT 0xa0d4
#define PSDS_POWER BIT(5)
#define PSDS_CSR_RESET_N BIT(2)
#define PSDS_GBOX_RESET_N BIT(1)
#define PSDS_SYNC_MASK (BIT(0) | BIT(10) | BIT(11) | BIT(12) | BIT(15))
#define PSDS_SYNC_GOAL (BIT(10) | BIT(11) | BIT(12) | BIT(15))

const struct rtl_pon_mode_configuration rtl_pon_modes[] = {
	{"epon", "realtek/rtl9617c/pon_serdes_epon.bin", 0x40c, 62, 1},
	{"epon-d10g", "realtek/rtl9617c/pon_serdes_epon_d10g.bin", 0x44c, 60, 2},
	{"epon-bi10g", "realtek/rtl9617c/pon_serdes_epon_bi10g.bin", 0x46c, 60, 3},
	{"gpon", "realtek/rtl9617c/pon_serdes_gpon.bin", 0x408, 61, 0},
	{"xgpon", "realtek/rtl9617c/pon_serdes_xgpon.bin", 0x448, 45, 0},
	{"xgspon", "realtek/rtl9617c/pon_serdes_xgspon.bin", 0x428, 45, 0},
};

const char *rtl_pon_mode_name(enum rtl_pon_mode mode)
{
	return rtl_pon_modes[mode].name;
}

void rtl_pon_update(void __iomem *reg, u32 mask, u32 value)
{
	writel((readl(reg) & ~mask) | value, reg);
}

static int rtl_pon_profile_validate(const struct firmware *fw)
{
	u32 rows;
	unsigned int i;

	if (fw->size < 12 || memcmp(fw->data, "TPON", 4) ||
	    get_unaligned_le32(fw->data + 4) != 1)
		return -EINVAL;
	rows = get_unaligned_le32(fw->data + 8);
	if (!rows || rows > 512 || fw->size != 12 + rows * 12)
		return -EINVAL;
	for (i = 0; i < rows; i++) {
		u32 offset = get_unaligned_le32(fw->data + 12 + i * 12);
		u32 delay = get_unaligned_le32(fw->data + 20 + i * 12);

		if (offset >= 0xc000 || (offset & 3) || delay > 1000000)
			return -EINVAL;
	}
	return 0;
}

static void rtl_pon_profile_load(struct rtl9617c_pon *pon, const struct firmware *fw)
{
	unsigned int i;

	pon->profile_rows = get_unaligned_le32(fw->data + 8);
	for (i = 0; i < pon->profile_rows; i++) {
		const u8 *record = fw->data + 12 + i * 12;
		u32 delay = get_unaligned_le32(record + 8);

		writel(get_unaligned_le32(record + 4), pon->mac + get_unaligned_le32(record));
		if (delay >= 1000)
			usleep_range(delay, delay + 100);
		else
			udelay(delay);
	}
}

static int rtl_pon_burst_polarity(struct rtl9617c_pon *pon, unsigned int page)
{
	u32 value;
	int ret;

	writel(BIT(31) | (page << 5) | 22, pon->mac + PSDS_ACCESS);
	ret = readl_poll_timeout(pon->mac + PSDS_ACCESS, value, !(value & BIT(31)), 1, 10000);
	if (ret)
		return ret;
	value = readl(pon->mac + PSDS_DATAOUT);
	value = (value & ~BIT(9)) | (pon->burst_polarity << 9);
	writel(value, pon->mac + PSDS_DATAIN);
	writel(BIT(31) | BIT(30) | (page << 5) | 22, pon->mac + PSDS_ACCESS);
	return readl_poll_timeout(pon->mac + PSDS_ACCESS, value, !(value & BIT(31)), 1, 10000);
}

static void rtl_pon_gearbox_release(struct rtl9617c_pon *pon)
{
	rtl_pon_ctrl_update(pon, PSDS_GBOX_RESET_N, 0);
	msleep(1);
	rtl_pon_ctrl_update(pon, PSDS_GBOX_RESET_N, PSDS_GBOX_RESET_N);
	msleep(100);
	pon->gearbox_ready = true;
}

int rtl_pon_serdes_restart_locked(struct rtl9617c_pon *pon)
{
	static const u32 cdr_reset[] = {0x80, 0xd0, 0x70, 0};
	u32 value, status;
	unsigned int i;
	int ret;

	lockdep_assert_held(&pon->control_lock);
	lockdep_assert_held(&pon->lock);
	/* Original aal_psds_reset leaves PRBS test paths running. */
	if (readl(pon->mac + PSDS_GBOX) & 3)
		return 0;
	writel(BIT(31) | 0x400, pon->mac + PSDS_ACCESS);
	ret = readl_poll_timeout(pon->mac + PSDS_ACCESS, status, !(status & BIT(31)), 1, 10000);
	if (ret)
		return ret;
	value = readl(pon->mac + PSDS_DATAOUT) & ~GENMASK(7, 4);
	for (i = 0; i < ARRAY_SIZE(cdr_reset); i++) {
		writel(value | cdr_reset[i], pon->mac + PSDS_DATAIN);
		writel(BIT(31) | BIT(30) | 0x400, pon->mac + PSDS_ACCESS);
		ret = readl_poll_timeout(pon->mac + PSDS_ACCESS, status, !(status & BIT(31)), 1, 10000);
		if (ret)
			return ret;
		msleep(1);
	}
	msleep(10);
	rtl_pon_gearbox_release(pon);
	rtl_pon_update(pon->mac + RTL_SERDES_A084, BIT(0), BIT(0));
	msleep(1);
	/* Activation also starts on LOS; expose the original RX-init wait result. */
	pon->sync_result = readl_poll_timeout(pon->mac + PSDS_STATUS, pon->serdes_status,
		(pon->serdes_status & 0x8c01) == 0x8c00, 1000, 1000000);
	pon->rx_synced = (pon->serdes_status & PSDS_SYNC_MASK) == PSDS_SYNC_GOAL;
	if (!rtl_pon_mode_is_epon(pon->mode) && pon->rx_synced)
		rtl_pon_update(pon->epon_control, BIT(0), 0);
	return 0;
}

static void rtl_pon_serdes_work(struct work_struct *work)
{
	struct rtl9617c_pon *pon = container_of(to_delayed_work(work), struct rtl9617c_pon, serdes_work);

	mutex_lock(&pon->lock);
	if (!pon->serdes_configured || !rtl_pon_serdes_csr_ready(pon))
		goto unlock;
	pon->serdes_status = readl(pon->mac + PSDS_STATUS);
	if ((pon->serdes_status & PSDS_SYNC_MASK) == PSDS_SYNC_GOAL) {
		/* Complete the original ITU handoff when initial LOS delayed sync. */
		if (!rtl_pon_mode_is_epon(pon->mode) &&
		    (!pon->rx_synced || (readl(pon->epon_control) & BIT(0))))
			rtl_pon_update(pon->epon_control, BIT(0), 0);
		if (!pon->rx_synced)
			dev_info(pon->dev, "%s SerDes RX clocks synchronized\n", rtl_pon_mode_name(pon->mode));
		pon->sync_result = 0;
		pon->rx_synced = true;
	} else {
		pon->rx_synced = false;
		pon->sync_result = -ENOLINK;
	}
	if (pon->serdes_configured)
		schedule_delayed_work(&pon->serdes_work, HZ);
unlock:
	mutex_unlock(&pon->lock);
}

void rtl_pon_serdes_init_work(struct rtl9617c_pon *pon)
{
	INIT_DELAYED_WORK(&pon->serdes_work, rtl_pon_serdes_work);
	INIT_DELAYED_WORK(&pon->gpon_recovery_work, rtl_pon_gpon_recovery);
	INIT_DELAYED_WORK(&pon->xgpon_recovery_work, rtl_pon_xgpon_recovery);
	INIT_DELAYED_WORK(&pon->xgpon_health_work, rtl_pon_xgpon_health);
}

void rtl_pon_serdes_stop_work(struct rtl9617c_pon *pon)
{
	cancel_delayed_work_sync(&pon->serdes_work);
	cancel_delayed_work_sync(&pon->gpon_recovery_work);
	cancel_delayed_work_sync(&pon->xgpon_recovery_work);
	cancel_delayed_work_sync(&pon->xgpon_health_work);
}

int rtl_pon_serdes_configure_locked(struct rtl9617c_pon *pon, enum rtl_pon_mode mode)
{
	const struct firmware *fw = NULL;
	const struct rtl_pon_mode_configuration *configuration = &rtl_pon_modes[mode];
	bool epon = rtl_pon_mode_is_epon(mode);
	bool power_gated = false;
	int ret;

	lockdep_assert_held(&pon->control_lock);
	ret = request_firmware_direct(&fw, configuration->profile, pon->dev);
	if (ret)
		return ret;
	ret = rtl_pon_profile_validate(fw);
	if (ret)
		goto release;
	ret = rtl_pon_stop_locked(pon);
	if (!ret) {
		mutex_lock(&pon->lock);
		ret = rtl_pon_itu_paths_invalidate(pon, mode);
		mutex_unlock(&pon->lock);
	}
	if (ret) {
		mutex_lock(&pon->lock);
		pon->serdes_error = ret;
		mutex_unlock(&pon->lock);
		goto release;
	}
	cancel_delayed_work_sync(&pon->serdes_work);
	mutex_lock(&pon->lock);
	pon->xgpon_auto_recover = false;
	pon->xgpon_auto_recover_retries = 0;
	pon->serdes_configured = false;
	pon->gearbox_ready = false;
	pon->rx_synced = false;
	pon->mac_prepared = false;
	pon->puc_configured = false;
	pon->pdc_configured = false;
	pon->xgpon_pending_valid = false;
	/* Original family deinit resets both data blocks before the new mode. */
	rtl_pon_ctrl_update(pon, BIT(8) | BIT(9), 0);
	msleep(100);
	pon->mode = mode;
	pon->puc_agr_en = false;
	pon->puc_agr_kbps = 0;
	pon->tbf_handle = 0;
	pon->tbf_ifindex = 0;
	rtl_pon_update(pon->optical_control, BIT(30), pon->los_invert << 30);
	rtl_pon_ctrl_update(pon, BIT(0), epon ? BIT(0) : 0);
	if (epon)
		rtl_pon_update(pon->epon_control, GENMASK(17, 16), configuration->epon_onu_mode << 16);
	else
		rtl_pon_update(pon->gpon_control, BIT(8) | BIT(9),
			mode == RTL_PON_GPON ? 0 : BIT(9) | (mode == RTL_PON_XGSPON ? BIT(8) : 0));
	rtl_pon_update(pon->serdes_init, PSDS_POWER, 0);
	power_gated = true;
	msleep(1);
	rtl_pon_ctrl_update(pon, PSDS_CSR_RESET_N, 0);
	msleep(1);
	rtl_pon_ctrl_update(pon, PSDS_CSR_RESET_N, PSDS_CSR_RESET_N);
	msleep(100);
	rtl_pon_update(pon->mac + PSDS_MODE, GENMASK(10, 0), configuration->sds_mode);
	udelay(10);
	rtl_pon_profile_load(pon, fw);
	ret = rtl_pon_burst_polarity(pon, configuration->burst_page);
	if (ret)
		goto unlock;
	if (!epon) {
		/* The GPL ITU out-of-reset sequence disables automatic LOS resets. */
		rtl_pon_update(pon->epon_control, BIT(0), BIT(0));
		rtl_pon_update(pon->mac + RTL_EPON_01C8, BIT(31), BIT(31));
	}
	rtl_pon_update(pon->serdes_init, PSDS_POWER, PSDS_POWER);
	power_gated = false;
	msleep(100);
	pon->sync_result = readl_poll_timeout(pon->mac + PSDS_STATUS, pon->serdes_status,
		(pon->serdes_status & PSDS_SYNC_MASK) == PSDS_SYNC_GOAL, 1000, 1000000);
	if (!epon && !pon->sync_result)
		rtl_pon_update(pon->epon_control, BIT(0), 0);
	/* The original out_of_reset sequence resets the gearbox even on LOS. */
	rtl_pon_gearbox_release(pon);
	pon->serdes_configured = true;
	pon->rx_synced = !pon->sync_result;
	schedule_delayed_work(&pon->serdes_work, HZ);
	rtl_pon_update(pon->mac + PSDS_GBOX, GENMASK(7, 4), BIT(4) | BIT(6));
	msleep(1);
	dev_info(pon->dev, "%s SerDes: %u profile writes, status=%08x\n",
		 rtl_pon_mode_name(mode), pon->profile_rows, pon->serdes_status);
unlock:
	/*
	 * PSDS_POWER gates the PON SerDes power domain and no other runtime
	 * path restores it. Re-enable it on error exit so a failed burst
	 * polarity write cannot strand the block unpowered until reboot.
	 */
	if (power_gated)
		rtl_pon_update(pon->serdes_init, PSDS_POWER, PSDS_POWER);
	pon->serdes_error = ret;
	mutex_unlock(&pon->lock);
release:
	release_firmware(fw);
	return ret;
}

ssize_t rtl_pon_serdes_state(struct rtl9617c_pon *pon, char *buf)
{
	u32 status;

	lockdep_assert_held(&pon->lock);
	if (!rtl_pon_serdes_csr_ready(pon))
		return sysfs_emit(buf,
			"mode=%s configured=%u profile_rows=%u error=%d sync_result=%d state=reset gearbox_ready=%u init_reg=%08x\n",
			rtl_pon_mode_name(pon->mode), pon->serdes_configured, pon->profile_rows,
			pon->serdes_error, pon->sync_result, pon->gearbox_ready,
			readl(pon->serdes_init));
	status = readl(pon->mac + PSDS_STATUS);

	return sysfs_emit(buf,
		"mode=%s configured=%u profile_rows=%u error=%d sync_result=%d status=%08x rx_los=%u rx_clock=%u tx_clock=%u mpcp_clock=%u ber_notify=%u gearbox_ready=%u mode_reg=%08x gearbox_reg=%08x init_reg=%08x\n",
		rtl_pon_mode_name(pon->mode), pon->serdes_configured, pon->profile_rows,
		pon->serdes_error, pon->sync_result, status, !!(status & BIT(0)), !!(status & BIT(10)),
		!!(status & BIT(11)), !!(status & BIT(12)), !!(status & BIT(15)), pon->gearbox_ready,
		readl(pon->mac + PSDS_MODE), readl(pon->mac + PSDS_GBOX), readl(pon->serdes_init));
}

ssize_t rtl_pon_serdes_registers(struct rtl9617c_pon *pon, char *buf)
{
	static const unsigned int addresses[] = {0x400, 0x420, 0x424, 0x429, 0x780, 0x796, 0x79f};
	ssize_t length = 0;
	unsigned int i;
	u32 status;
	int ret;

	lockdep_assert_held(&pon->lock);
	if (!rtl_pon_serdes_csr_ready(pon))
		return -EAGAIN;
	for (i = 0; i < ARRAY_SIZE(addresses); i++) {
		writel(BIT(31) | addresses[i], pon->mac + PSDS_ACCESS);
		ret = readl_poll_timeout(pon->mac + PSDS_ACCESS, status, !(status & BIT(31)), 1, 10000);
		if (ret)
			return ret;
		length += scnprintf(buf + length, PAGE_SIZE - length, "%04x=%04x\n",
			addresses[i], readl(pon->mac + PSDS_DATAOUT));
	}
	return length;
}

static ssize_t serdes_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_pon *pon = dev_get_drvdata(dev);
	ssize_t size;

	mutex_lock(&pon->lock);
	size = rtl_pon_serdes_state(pon, buf);
	mutex_unlock(&pon->lock);
	return size;
}

static ssize_t serdes_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct rtl9617c_pon *pon = dev_get_drvdata(dev);
	unsigned int mode;
	int ret;

	for (mode = 0; mode < RTL_PON_MODE_COUNT; mode++)
		if (sysfs_streq(buf, rtl_pon_mode_name(mode)))
			break;
	if (mode == RTL_PON_MODE_COUNT)
		return -EINVAL;
	ret = rtl_pon_serdes_configure(pon, mode);
	return ret ? ret : count;
}
DEVICE_ATTR_RW(serdes);

static ssize_t serdes_registers_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_pon *pon = dev_get_drvdata(dev);
	ssize_t size;
	mutex_lock(&pon->lock);
	size = rtl_pon_serdes_registers(pon, buf);
	mutex_unlock(&pon->lock);
	return size;
}
DEVICE_ATTR_RO(serdes_registers);

static ssize_t optical_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_pon *pon = dev_get_drvdata(dev);
	u32 status = readl(pon->optical_status);
	return sysfs_emit(buf, "control=%08x status=%08x rx_los=%u module_absent=%u tx_signal_detect=%u tx_fault=%u tx_disabled=%u irq_count=%u last_irq=%08x xgpon_rogue_at0=%u xgpon_rogue_at1=%u xgpon_rogue_pending=%u\n",
		readl(pon->optical_control), status, !!(status & BIT(3)), !!(status & BIT(2)),
		!!(status & BIT(1)), !!(status & BIT(0)), gpiod_get_value_cansleep(pon->tx_disable),
		pon->optical_irq_count, pon->last_optical_irq,
		READ_ONCE(pon->xgpon_rogue_count[0]), READ_ONCE(pon->xgpon_rogue_count[1]),
		READ_ONCE(pon->xgpon_rogue_pending));
}
DEVICE_ATTR_RO(optical);

static ssize_t transceiver_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_pon *pon = dev_get_drvdata(dev);

	return rtl9617c_bosa_diagnostics(pon->bosa_dev, buf);
}
DEVICE_ATTR_RO(transceiver);

static ssize_t bosa_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct rtl9617c_pon *pon = dev_get_drvdata(dev);

	return rtl9617c_bosa_state(pon->bosa_dev, buf);
}

static ssize_t bosa_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	struct rtl9617c_pon *pon = dev_get_drvdata(dev);
	bool prepare;
	int ret = kstrtobool(buf, &prepare);

	if (ret)
		return ret;
	if (!prepare)
		return -EINVAL;
	mutex_lock(&pon->control_lock);
	ret = rtl_pon_stop_locked(pon);
	if (!ret)
		ret = rtl9617c_bosa_prepare(pon->bosa_dev);
	mutex_unlock(&pon->control_lock);
	return ret ? ret : count;
}
DEVICE_ATTR_RW(bosa);
