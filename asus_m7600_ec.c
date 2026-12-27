// SPDX-License-Identifier: GPL-2.0
/*
 * asus_m7600_ec.c - Linux hwmon driver for ASUS Vivobook Pro 16X M7600 EC
 *
 * Directly controls dual cooling fans and reads thermal telemetry on the
 * ITE IT5125E Embedded Controller via its indirect 16-bit XRAM bridge (I2EC)
 * on I/O ports 0x0381-0x0383, synchronized with ACPI AML via CMUT and the
 * ACPI Global Lock.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/dmi.h>
#include <linux/errno.h>
#include <linux/hwmon.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/reboot.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#define DRV_NAME		"asus_m7600_ec"
#define DRV_VERSION		"0.1.0"

#define EC_MUTEX_TIMEOUT_MS	1000
#define EC_GLK_TIMEOUT_MS	1000
#define EC_GUARD_INTERVAL_MS	1000
#define EC_CRIT_HYSTERESIS_C	5
#define EC_CPU_INVALID_LIMIT	3

/* Fan channel indices */
enum asus_m7600_fan_id {
	FAN_CPU = 0,
	FAN_GPU = 1,
	FAN_COUNT = 2,
};

/* Fan control modes (matching hwmon pwm*_enable ABI) */
#define FAN_MODE_BOOST		0
#define FAN_MODE_MANUAL		1
#define FAN_MODE_AUTO		2

/* Fan control flag bits in page 0xC6 (+0x00) */
#define EC_FLAG_FAN_BOOST	BIT(6)
#define EC_FLAG_FAN_ENABLE	BIT(7)
#define EC_FLAG_FAN_CTRL_MASK	(EC_FLAG_FAN_ENABLE | EC_FLAG_FAN_BOOST)

/* Module parameters */
static int cpu_crit_c = 95;
module_param(cpu_crit_c, int, 0444);
MODULE_PARM_DESC(cpu_crit_c,
		 "CPU critical hardware-boost latch threshold in C (75-100, default 95)");

static int gpu_crit_c = 87;
module_param(gpu_crit_c, int, 0444);
MODULE_PARM_DESC(gpu_crit_c,
		 "GPU critical hardware-boost latch threshold in C (70-95, default 87)");

static bool auto_on_resume;
module_param(auto_on_resume, bool, 0644);
MODULE_PARM_DESC(auto_on_resume,
		 "Stay in BIOS auto fan mode after suspend/resume (default false)");

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force,
		 "Bypass DMI and BIOS version check (IT5125E chip ID check remains mandatory)");

struct asus_m7600_fan_regs {
	const char *label;
	u8 flag;
	u8 shadow;
	u8 rpm_lo;
	u8 rpm_hi;
	u8 dcr;
	u8 mirror_lo;
	u8 mirror_hi;
};

struct asus_m7600_variant {
	const char *name;
	const char *verified_bios;
	const char *aml_mutex_path;

	u16 port_addr_hi;
	u16 port_addr_lo;
	u16 port_data;

	u8 page_default;
	u8 page_gctrl;
	u8 page_pwm;
	u8 page_fan;
	u8 page_acpi;

	u8 reg_chip_id_hi;
	u8 reg_chip_id_lo;
	u8 reg_chip_ver;
	u16 expected_chip_id;

	u8 reg_ctr0;
	u8 expected_ctr0;

	u8 reg_temp_cpu;
	u8 reg_temp_gpu;
	u8 reg_temp_skin;

	struct asus_m7600_fan_regs fans[FAN_COUNT];
};

static const struct asus_m7600_variant asus_m7600qe_variant = {
	.name			= "M7600QE",
	.verified_bios		= "M7600QE.312",
	.aml_mutex_path		= "\\_SB.PCI0.SBRG.EC0.CMUT",

	.port_addr_hi		= 0x0381,
	.port_addr_lo		= 0x0382,
	.port_data		= 0x0383,

	.page_default		= 0xC9,
	.page_gctrl		= 0x20,
	.page_pwm		= 0x18,
	.page_fan		= 0xC6,
	.page_acpi		= 0xC9,

	.reg_chip_id_hi		= 0x00,
	.reg_chip_id_lo		= 0x01,
	.reg_chip_ver		= 0x02,
	.expected_chip_id	= 0x5125,

	.reg_ctr0		= 0x01,
	.expected_ctr0		= 0xFF,

	.reg_temp_cpu		= 0x98,
	.reg_temp_gpu		= 0xC1,
	.reg_temp_skin		= 0xC0,

	.fans = {
		[FAN_CPU] = {
			.label		= "cpu_fan",
			.flag		= 0x10,
			.shadow		= 0x15,
			.rpm_lo		= 0x18,
			.rpm_hi		= 0x19,
			.dcr		= 0x07, /* DCR5 */
			.mirror_lo	= 0x9C, /* THL0 */
			.mirror_hi	= 0x9D, /* THH0 */
		},
		[FAN_GPU] = {
			.label		= "gpu_fan",
			.flag		= 0x20,
			.shadow		= 0x25,
			.rpm_lo		= 0x28,
			.rpm_hi		= 0x29,
			.dcr		= 0x05, /* DCR3 */
			.mirror_lo	= 0x9E, /* THL1 */
			.mirror_hi	= 0x9F, /* THH1 */
		},
	},
};

static const struct dmi_system_id asus_m7600_dmi_table[] = {
	{
		.ident = "ASUS Vivobook Pro 16X M7600QE",
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "ASUSTeK COMPUTER INC."),
			DMI_EXACT_MATCH(DMI_BOARD_NAME, "M7600QE"),
		},
		.driver_data = (void *)&asus_m7600qe_variant,
	},
	{ }
};
MODULE_DEVICE_TABLE(dmi, asus_m7600_dmi_table);

struct asus_m7600_fan_state {
	u8 user_mode;
	u8 target_pwm;
	bool crit_latched;
	bool rpm_mirrored;
	u16 last_mirrored_rpm;
};

struct asus_m7600_data {
	struct device *dev;
	const struct asus_m7600_variant *variant;
	acpi_handle aml_mutex;

	struct mutex lock;
	struct delayed_work guard_work;
	struct notifier_block reboot_nb;
	struct notifier_block panic_nb;

	struct asus_m7600_fan_state fan[FAN_COUNT];
	u32 cpu_invalid_ticks;
	bool unloading;
	bool suspended;
};

struct asus_m7600_lock_ctx {
	u32 glk_handle;
};

/* Global state used during init/probe and atomic panic restore */
static const struct asus_m7600_variant *selected_variant;
static const struct asus_m7600_variant *panic_variant;
static struct platform_device *asus_m7600_pdev;
static int probe_err;

/* Low-level I2EC primitives — caller must hold asus_m7600_ec_lock() */
static inline u8 ec_raw_read_u8(const struct asus_m7600_variant *v,
				u8 page, u8 reg)
{
	outb(page, v->port_addr_hi);
	outb(reg, v->port_addr_lo);
	return inb(v->port_data);
}

static inline void ec_raw_write_u8(const struct asus_m7600_variant *v,
				   u8 page, u8 reg, u8 val)
{
	outb(page, v->port_addr_hi);
	outb(reg, v->port_addr_lo);
	outb(val, v->port_data);
}

/*
 * Note on I/O port ownership: request_region(0x0381, 3, ...) is intentionally
 * omitted to stay compatible with ACPI DSDT SystemIO OperationRegions (BRIH /
 * BRAM), matching mainline drivers/hwmon/asus-ec-sensors.c. Synchronization
 * is enforced via CMUT (outer) and the ACPI Global Lock (inner). Userspace
 * /dev/port bypasses ioport_resource regardless.
 */
static int asus_m7600_ec_lock(struct asus_m7600_data *data,
			      struct asus_m7600_lock_ctx *ctx)
{
	acpi_status st;

	mutex_lock(&data->lock);

	st = acpi_acquire_mutex(data->aml_mutex, NULL, EC_MUTEX_TIMEOUT_MS);
	if (ACPI_FAILURE(st)) {
		dev_warn_ratelimited(data->dev,
				     "failed to acquire AML mutex (%s)\n",
				     acpi_format_exception(st));
		mutex_unlock(&data->lock);
		return -EBUSY;
	}

	st = acpi_acquire_global_lock(EC_GLK_TIMEOUT_MS, &ctx->glk_handle);
	if (ACPI_FAILURE(st)) {
		dev_warn_ratelimited(data->dev,
				     "failed to acquire ACPI Global Lock (%s)\n",
				     acpi_format_exception(st));
		acpi_release_mutex(data->aml_mutex, NULL);
		mutex_unlock(&data->lock);
		return -EBUSY;
	}

	return 0;
}

static void asus_m7600_ec_unlock(struct asus_m7600_data *data,
				 struct asus_m7600_lock_ctx *ctx)
{
	const struct asus_m7600_variant *v = data->variant;

	/* CRITICAL INVARIANT: Always leave BRAH parked at 0xC9 for AML */
	outb(v->page_default, v->port_addr_hi);

	acpi_release_global_lock(ctx->glk_handle);
	acpi_release_mutex(data->aml_mutex, NULL);
	mutex_unlock(&data->lock);
}

/* Fan register helpers — caller must hold asus_m7600_ec_lock() */
static u16 ec_read_fan_rpm_locked(const struct asus_m7600_variant *v, int ch)
{
	const struct asus_m7600_fan_regs *fr = &v->fans[ch];
	u8 lo = ec_raw_read_u8(v, v->page_fan, fr->rpm_lo);
	u8 hi = ec_raw_read_u8(v, v->page_fan, fr->rpm_hi);

	return ((u16)hi << 8) | lo;
}

static void ec_mirror_fan_rpm_locked(struct asus_m7600_data *data,
				     int ch, u16 rpm)
{
	const struct asus_m7600_variant *v = data->variant;
	const struct asus_m7600_fan_regs *fr = &v->fans[ch];
	struct asus_m7600_fan_state *fs = &data->fan[ch];

	if (fs->rpm_mirrored && fs->last_mirrored_rpm == rpm)
		return;

	ec_raw_write_u8(v, v->page_acpi, fr->mirror_lo, rpm & 0xFF);
	ec_raw_write_u8(v, v->page_acpi, fr->mirror_hi, rpm >> 8);
	fs->last_mirrored_rpm = rpm;
	fs->rpm_mirrored = true;
}

static void ec_apply_fan_manual_locked(const struct asus_m7600_variant *v,
				       int ch, u8 pwm)
{
	const struct asus_m7600_fan_regs *fr = &v->fans[ch];
	u8 flags = ec_raw_read_u8(v, v->page_fan, fr->flag);

	flags &= ~EC_FLAG_FAN_CTRL_MASK; /* preserve bits 5:0 */
	ec_raw_write_u8(v, v->page_fan, fr->flag, flags);
	ec_raw_write_u8(v, v->page_pwm, fr->dcr, pwm);
	ec_raw_write_u8(v, v->page_fan, fr->shadow, pwm);
}

static void ec_apply_fan_boost_locked(const struct asus_m7600_variant *v,
				      int ch)
{
	const struct asus_m7600_fan_regs *fr = &v->fans[ch];
	u8 flags = ec_raw_read_u8(v, v->page_fan, fr->flag);

	flags |= EC_FLAG_FAN_CTRL_MASK; /* preserve bits 5:0 */
	ec_raw_write_u8(v, v->page_fan, fr->flag, flags);
	ec_raw_write_u8(v, v->page_pwm, fr->dcr, 0xFF);
	ec_raw_write_u8(v, v->page_fan, fr->shadow, 0xFF);
}

static void ec_apply_fan_auto_locked(const struct asus_m7600_variant *v,
				     int ch)
{
	const struct asus_m7600_fan_regs *fr = &v->fans[ch];
	u8 flags = ec_raw_read_u8(v, v->page_fan, fr->flag);

	flags = (flags | EC_FLAG_FAN_ENABLE) & ~EC_FLAG_FAN_BOOST;
	ec_raw_write_u8(v, v->page_fan, fr->flag, flags);
}

static void ec_restore_both_auto_locked(struct asus_m7600_data *data)
{
	int ch;

	for (ch = 0; ch < FAN_COUNT; ch++)
		ec_apply_fan_auto_locked(data->variant, ch);
}

static bool asus_m7600_guard_needed_locked(const struct asus_m7600_data *data)
{
	int ch;

	for (ch = 0; ch < FAN_COUNT; ch++) {
		if (data->fan[ch].user_mode == FAN_MODE_MANUAL ||
		    data->fan[ch].crit_latched)
			return true;
	}
	return false;
}

/*
 * Must be called while holding data->lock. Uses only non-blocking
 * schedule_delayed_work() / cancel_delayed_work() (never _sync under lock)
 * so concurrent sysfs writes and guard ticks cannot lose a pending guard.
 */
static void asus_m7600_sync_guard_locked(struct asus_m7600_data *data,
					 unsigned long delay)
{
	if (!data->unloading && !data->suspended &&
	    asus_m7600_guard_needed_locked(data))
		schedule_delayed_work(&data->guard_work, delay);
	else
		cancel_delayed_work(&data->guard_work);
}

static void asus_m7600_restore_both_auto(struct asus_m7600_data *data,
					 const char *reason)
{
	struct asus_m7600_lock_ctx ctx;
	int ret;

	ret = asus_m7600_ec_lock(data, &ctx);
	if (ret) {
		dev_warn(data->dev,
			 "failed to lock EC for BIOS auto restore on %s (%d)\n",
			 reason, ret);
		return;
	}

	ec_restore_both_auto_locked(data);
	asus_m7600_ec_unlock(data, &ctx);
	dev_info(data->dev, "restored both fans to BIOS auto (%s)\n", reason);
}

/* Best-effort lock-free emergency restore for atomic panic context only */
static void
asus_m7600_emergency_restore_auto_nolock(const struct asus_m7600_variant *v)
{
	int ch;

	for (ch = 0; ch < FAN_COUNT; ch++) {
		u8 flag_reg = v->fans[ch].flag;
		u8 flags = ec_raw_read_u8(v, v->page_fan, flag_reg);
		u8 desired = (flags | EC_FLAG_FAN_ENABLE) & ~EC_FLAG_FAN_BOOST;

		ec_raw_write_u8(v, v->page_fan, flag_reg, desired);
	}
	outb(v->page_default, v->port_addr_hi);
}

static int asus_m7600_panic_notify(struct notifier_block *nb,
				   unsigned long action, void *ptr)
{
	const struct asus_m7600_variant *v = READ_ONCE(panic_variant);

	(void)nb;
	(void)action;
	(void)ptr;

	if (v)
		asus_m7600_emergency_restore_auto_nolock(v);

	return NOTIFY_DONE;
}

static int asus_m7600_reboot_notify(struct notifier_block *nb,
				    unsigned long action, void *ptr)
{
	struct asus_m7600_data *data =
		container_of(nb, struct asus_m7600_data, reboot_nb);

	(void)action;
	(void)ptr;

	mutex_lock(&data->lock);
	data->unloading = true;
	mutex_unlock(&data->lock);

	cancel_delayed_work_sync(&data->guard_work);
	asus_m7600_restore_both_auto(data, "reboot");

	return NOTIFY_DONE;
}

static void ec_restore_fan_user_mode_locked(struct asus_m7600_data *data,
					    int ch)
{
	const struct asus_m7600_variant *v = data->variant;
	struct asus_m7600_fan_state *fs = &data->fan[ch];

	if (fs->user_mode == FAN_MODE_MANUAL)
		ec_apply_fan_manual_locked(v, ch, fs->target_pwm);
	else if (fs->user_mode == FAN_MODE_BOOST)
		ec_apply_fan_boost_locked(v, ch);
	else
		ec_apply_fan_auto_locked(v, ch);
}

static void asus_m7600_guard_work_fn(struct work_struct *work)
{
	struct asus_m7600_data *data =
		container_of(to_delayed_work(work), struct asus_m7600_data,
			     guard_work);
	const struct asus_m7600_variant *v = data->variant;
	struct asus_m7600_lock_ctx ctx;
	u8 ecpu, egpt;
	u8 flags[FAN_COUNT], dcr[FAN_COUNT];
	u16 rpm[FAN_COUNT];
	bool released[FAN_COUNT] = { false, false };
	bool ecpu_valid;
	int ch, ret;

	ret = asus_m7600_ec_lock(data, &ctx);
	if (ret) {
		mutex_lock(&data->lock);
		asus_m7600_sync_guard_locked(data,
					     msecs_to_jiffies(EC_GUARD_INTERVAL_MS));
		mutex_unlock(&data->lock);
		return;
	}

	if (data->unloading || data->suspended ||
	    !asus_m7600_guard_needed_locked(data)) {
		asus_m7600_ec_unlock(data, &ctx);
		return;
	}

	/* Single locked snapshot */
	ecpu = ec_raw_read_u8(v, v->page_acpi, v->reg_temp_cpu);
	egpt = ec_raw_read_u8(v, v->page_acpi, v->reg_temp_gpu);
	for (ch = 0; ch < FAN_COUNT; ch++) {
		const struct asus_m7600_fan_regs *fr = &v->fans[ch];

		flags[ch] = ec_raw_read_u8(v, v->page_fan, fr->flag);
		dcr[ch] = ec_raw_read_u8(v, v->page_pwm, fr->dcr);
		rpm[ch] = ec_read_fan_rpm_locked(v, ch);
	}

	/* CPU critical thermal latch */
	ecpu_valid = (ecpu > 0 && ecpu < 0x80);
	if (ecpu_valid)
		data->cpu_invalid_ticks = 0;
	else if (data->cpu_invalid_ticks < EC_CPU_INVALID_LIMIT)
		data->cpu_invalid_ticks++;

	if (data->fan[FAN_CPU].crit_latched) {
		if (ecpu_valid && ecpu <= cpu_crit_c - EC_CRIT_HYSTERESIS_C) {
			data->fan[FAN_CPU].crit_latched = false;
			data->fan[FAN_CPU].rpm_mirrored = false;
			released[FAN_CPU] = true;
			ec_restore_fan_user_mode_locked(data, FAN_CPU);
			dev_info(data->dev,
				 "CPU critical latch released at %uC (mode=%u)\n",
				 ecpu, data->fan[FAN_CPU].user_mode);
		} else if ((flags[FAN_CPU] & EC_FLAG_FAN_CTRL_MASK) != EC_FLAG_FAN_CTRL_MASK ||
			   dcr[FAN_CPU] != 0xFF) {
			dev_warn(data->dev,
				 "CPU critical boost drift detected (flags=0x%02x dcr=%u): re-asserting boost\n",
				 flags[FAN_CPU], dcr[FAN_CPU]);
			ec_apply_fan_boost_locked(v, FAN_CPU);
		}
	} else if (data->fan[FAN_CPU].user_mode == FAN_MODE_MANUAL) {
		if ((ecpu_valid && ecpu >= cpu_crit_c) ||
		    data->cpu_invalid_ticks >= EC_CPU_INVALID_LIMIT) {
			data->fan[FAN_CPU].crit_latched = true;
			ec_apply_fan_boost_locked(v, FAN_CPU);
			if (ecpu_valid)
				dev_warn(data->dev,
					 "CPU critical temp %uC >= %dC: latching full-speed boost\n",
					 ecpu, cpu_crit_c);
			else
				dev_warn(data->dev,
					 "ECPU invalid for %u consecutive ticks (raw=0x%02x): latching full-speed boost\n",
					 data->cpu_invalid_ticks, ecpu);
		}
	}

	/* GPU critical thermal latch */
	if (data->fan[FAN_GPU].crit_latched) {
		if (egpt < 0x80 && egpt <= gpu_crit_c - EC_CRIT_HYSTERESIS_C) {
			data->fan[FAN_GPU].crit_latched = false;
			data->fan[FAN_GPU].rpm_mirrored = false;
			released[FAN_GPU] = true;
			ec_restore_fan_user_mode_locked(data, FAN_GPU);
			dev_info(data->dev,
				 "GPU critical latch released at %uC (mode=%u)\n",
				 egpt, data->fan[FAN_GPU].user_mode);
		} else if ((flags[FAN_GPU] & EC_FLAG_FAN_CTRL_MASK) != EC_FLAG_FAN_CTRL_MASK ||
			   dcr[FAN_GPU] != 0xFF) {
			dev_warn(data->dev,
				 "GPU critical boost drift detected (flags=0x%02x dcr=%u): re-asserting boost\n",
				 flags[FAN_GPU], dcr[FAN_GPU]);
			ec_apply_fan_boost_locked(v, FAN_GPU);
		}
	} else if (data->fan[FAN_GPU].user_mode == FAN_MODE_MANUAL) {
		if (egpt > 0 && egpt < 0x80 && egpt >= gpu_crit_c) {
			data->fan[FAN_GPU].crit_latched = true;
			ec_apply_fan_boost_locked(v, FAN_GPU);
			dev_warn(data->dev,
				 "GPU critical temp %uC >= %dC: latching full-speed boost\n",
				 egpt, gpu_crit_c);
		}
	}

	/* EC drift re-assertion and asus-nb-wmi RPM mirroring */
	for (ch = 0; ch < FAN_COUNT; ch++) {
		struct asus_m7600_fan_state *fs = &data->fan[ch];

		if (fs->user_mode != FAN_MODE_MANUAL || fs->crit_latched)
			continue;

		if (!released[ch] &&
		    ((flags[ch] & EC_FLAG_FAN_CTRL_MASK) != 0 ||
		     dcr[ch] != fs->target_pwm)) {
			dev_info(data->dev,
				 "%s drift detected (flags=0x%02x dcr=%u target=%u): re-asserting manual PWM\n",
				 v->fans[ch].label, flags[ch], dcr[ch],
				 fs->target_pwm);
			ec_apply_fan_manual_locked(v, ch, fs->target_pwm);
		}

		ec_mirror_fan_rpm_locked(data, ch, rpm[ch]);
	}

	asus_m7600_sync_guard_locked(data,
				     msecs_to_jiffies(EC_GUARD_INTERVAL_MS));
	asus_m7600_ec_unlock(data, &ctx);
}

/* hwmon callbacks */
static umode_t asus_m7600_hwmon_is_visible(const void *drvdata,
					   enum hwmon_sensor_types type,
					   u32 attr, int channel)
{
	(void)drvdata;
	(void)attr;
	(void)channel;

	switch (type) {
	case hwmon_fan:
		return 0444;
	case hwmon_pwm:
		return 0644;
	case hwmon_temp:
		return 0444;
	default:
		return 0;
	}
}

static int asus_m7600_hwmon_read(struct device *dev,
				 enum hwmon_sensor_types type,
				 u32 attr, int channel, long *val)
{
	struct asus_m7600_data *data = dev_get_drvdata(dev);
	const struct asus_m7600_variant *v = data->variant;
	struct asus_m7600_lock_ctx ctx;
	u8 reg, raw;
	u16 rpm;
	int ret;

	switch (type) {
	case hwmon_fan:
		if (attr != hwmon_fan_input || channel < 0 || channel >= FAN_COUNT)
			return -EOPNOTSUPP;

		ret = asus_m7600_ec_lock(data, &ctx);
		if (ret)
			return ret;

		rpm = ec_read_fan_rpm_locked(v, channel);
		if (data->fan[channel].user_mode == FAN_MODE_MANUAL &&
		    !data->fan[channel].crit_latched)
			ec_mirror_fan_rpm_locked(data, channel, rpm);

		asus_m7600_ec_unlock(data, &ctx);
		*val = rpm;
		return 0;

	case hwmon_pwm:
		if (channel < 0 || channel >= FAN_COUNT)
			return -EOPNOTSUPP;

		if (attr == hwmon_pwm_input) {
			ret = asus_m7600_ec_lock(data, &ctx);
			if (ret)
				return ret;

			*val = ec_raw_read_u8(v, v->page_pwm,
					      v->fans[channel].dcr);
			asus_m7600_ec_unlock(data, &ctx);
			return 0;
		}

		if (attr == hwmon_pwm_enable) {
			mutex_lock(&data->lock);
			*val = data->fan[channel].crit_latched ?
				FAN_MODE_BOOST : data->fan[channel].user_mode;
			mutex_unlock(&data->lock);
			return 0;
		}

		return -EOPNOTSUPP;

	case hwmon_temp:
		if (attr == hwmon_temp_crit) {
			if (channel == 0) {
				*val = (long)cpu_crit_c * 1000;
				return 0;
			}
			if (channel == 1) {
				*val = (long)gpu_crit_c * 1000;
				return 0;
			}
			return -EOPNOTSUPP;
		}

		if (attr != hwmon_temp_input)
			return -EOPNOTSUPP;

		switch (channel) {
		case 0:
			reg = v->reg_temp_cpu;
			break;
		case 1:
			reg = v->reg_temp_gpu;
			break;
		case 2:
			reg = v->reg_temp_skin;
			break;
		default:
			return -EOPNOTSUPP;
		}

		ret = asus_m7600_ec_lock(data, &ctx);
		if (ret)
			return ret;

		raw = ec_raw_read_u8(v, v->page_acpi, reg);
		asus_m7600_ec_unlock(data, &ctx);

		if (raw >= 0x80)
			return -ENODATA;

		*val = (long)raw * 1000;
		return 0;

	default:
		return -EOPNOTSUPP;
	}
}

static int asus_m7600_hwmon_read_string(struct device *dev,
					enum hwmon_sensor_types type,
					u32 attr, int channel,
					const char **str)
{
	struct asus_m7600_data *data = dev_get_drvdata(dev);
	const struct asus_m7600_variant *v = data->variant;

	switch (type) {
	case hwmon_fan:
		if (attr != hwmon_fan_label || channel < 0 || channel >= FAN_COUNT)
			return -EOPNOTSUPP;
		*str = v->fans[channel].label;
		return 0;

	case hwmon_temp:
		if (attr != hwmon_temp_label)
			return -EOPNOTSUPP;
		switch (channel) {
		case 0:
			*str = "ec_cpu";
			return 0;
		case 1:
			*str = "ec_gpu";
			return 0;
		case 2:
			*str = "ec_skin";
			return 0;
		default:
			return -EOPNOTSUPP;
		}

	default:
		return -EOPNOTSUPP;
	}
}

static int asus_m7600_hwmon_write(struct device *dev,
				  enum hwmon_sensor_types type,
				  u32 attr, int channel, long val)
{
	struct asus_m7600_data *data = dev_get_drvdata(dev);
	const struct asus_m7600_variant *v = data->variant;
	struct asus_m7600_lock_ctx ctx;
	struct asus_m7600_fan_state *fs;
	int ret;

	if (type != hwmon_pwm || channel < 0 || channel >= FAN_COUNT)
		return -EOPNOTSUPP;

	fs = &data->fan[channel];

	if (attr == hwmon_pwm_input) {
		if (val < 0 || val > 255)
			return -EINVAL;

		ret = asus_m7600_ec_lock(data, &ctx);
		if (ret)
			return ret;

		if (data->unloading) {
			ret = -ENODEV;
		} else if (fs->crit_latched) {
			ret = -EBUSY;
		} else if (fs->user_mode != FAN_MODE_MANUAL) {
			ret = -EPERM;
		} else {
			fs->target_pwm = (u8)val;
			ec_apply_fan_manual_locked(v, channel, fs->target_pwm);
		}

		asus_m7600_ec_unlock(data, &ctx);
		return ret;
	}

	if (attr == hwmon_pwm_enable) {
		if (val < FAN_MODE_BOOST || val > FAN_MODE_AUTO)
			return -EINVAL;

		ret = asus_m7600_ec_lock(data, &ctx);
		if (ret)
			return ret;

		if (data->unloading) {
			ret = -ENODEV;
			goto out_unlock;
		}

		switch (val) {
		case FAN_MODE_BOOST:
			fs->user_mode = FAN_MODE_BOOST;
			fs->target_pwm = 0xFF;
			fs->rpm_mirrored = false;
			ec_apply_fan_boost_locked(v, channel);
			break;

		case FAN_MODE_MANUAL:
			if (fs->crit_latched) {
				ret = -EBUSY;
				goto out_unlock;
			}
			if (fs->user_mode != FAN_MODE_MANUAL) {
				/* Smooth handoff: seed target_pwm from live DCR */
				fs->target_pwm = ec_raw_read_u8(v, v->page_pwm,
								v->fans[channel].dcr);
			}
			fs->user_mode = FAN_MODE_MANUAL;
			fs->rpm_mirrored = false;
			ec_apply_fan_manual_locked(v, channel, fs->target_pwm);
			break;

		case FAN_MODE_AUTO:
			fs->user_mode = FAN_MODE_AUTO;
			fs->crit_latched = false;
			fs->rpm_mirrored = false;
			ec_apply_fan_auto_locked(v, channel);
			break;
		}

		asus_m7600_sync_guard_locked(data,
					     msecs_to_jiffies(EC_GUARD_INTERVAL_MS));
out_unlock:
		asus_m7600_ec_unlock(data, &ctx);
		return ret;
	}

	return -EOPNOTSUPP;
}

static const struct hwmon_ops asus_m7600_hwmon_ops = {
	.is_visible	= asus_m7600_hwmon_is_visible,
	.read		= asus_m7600_hwmon_read,
	.read_string	= asus_m7600_hwmon_read_string,
	.write		= asus_m7600_hwmon_write,
};

static const struct hwmon_channel_info * const asus_m7600_info[] = {
	HWMON_CHANNEL_INFO(fan,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL),
	HWMON_CHANNEL_INFO(pwm,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	HWMON_CHANNEL_INFO(temp,
			   HWMON_T_INPUT | HWMON_T_LABEL | HWMON_T_CRIT,
			   HWMON_T_INPUT | HWMON_T_LABEL | HWMON_T_CRIT,
			   HWMON_T_INPUT | HWMON_T_LABEL),
	NULL
};

static const struct hwmon_chip_info asus_m7600_chip_info = {
	.ops	= &asus_m7600_hwmon_ops,
	.info	= asus_m7600_info,
};

/* Platform driver lifecycle */
static int asus_m7600_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct asus_m7600_variant *v = selected_variant;
	struct asus_m7600_data *data;
	struct asus_m7600_lock_ctx ctx;
	struct device *hwmon_dev;
	acpi_status st;
	u8 id_hi, id_lo, ver, ctr0;
	u16 chip_id;
	int ch, ret;

	probe_err = 0;

	if (!v) {
		probe_err = -ENODEV;
		return -ENODEV;
	}

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data) {
		probe_err = -ENOMEM;
		return -ENOMEM;
	}

	data->dev = dev;
	data->variant = v;
	mutex_init(&data->lock);
	INIT_DELAYED_WORK(&data->guard_work, asus_m7600_guard_work_fn);

	st = acpi_get_handle(NULL, (acpi_string)v->aml_mutex_path,
			     &data->aml_mutex);
	if (ACPI_FAILURE(st)) {
		dev_err(dev, "failed to resolve ACPI mutex %s (%s)\n",
			v->aml_mutex_path, acpi_format_exception(st));
		probe_err = -ENODEV;
		return -ENODEV;
	}

	/* Mandatory live silicon & PWM sanity check (even with force=1) */
	ret = asus_m7600_ec_lock(data, &ctx);
	if (ret) {
		probe_err = ret;
		return ret;
	}

	id_hi = ec_raw_read_u8(v, v->page_gctrl, v->reg_chip_id_hi);
	id_lo = ec_raw_read_u8(v, v->page_gctrl, v->reg_chip_id_lo);
	ver = ec_raw_read_u8(v, v->page_gctrl, v->reg_chip_ver);
	ctr0 = ec_raw_read_u8(v, v->page_pwm, v->reg_ctr0);
	chip_id = ((u16)id_hi << 8) | id_lo;

	if (chip_id != v->expected_chip_id || ctr0 != v->expected_ctr0) {
		asus_m7600_ec_unlock(data, &ctx);
		dev_err(dev,
			"EC sanity check failed (id=0x%04x expected 0x%04x, CTR0=0x%02x expected 0x%02x)\n",
			chip_id, v->expected_chip_id, ctr0, v->expected_ctr0);
		probe_err = -ENODEV;
		return -ENODEV;
	}

	/* Non-intrusive initial fan state sync (no EC writes during probe) */
	for (ch = 0; ch < FAN_COUNT; ch++) {
		const struct asus_m7600_fan_regs *fr = &v->fans[ch];
		u8 flags = ec_raw_read_u8(v, v->page_fan, fr->flag);
		u8 live_dcr = ec_raw_read_u8(v, v->page_pwm, fr->dcr);

		if ((flags & EC_FLAG_FAN_CTRL_MASK) == EC_FLAG_FAN_CTRL_MASK) {
			data->fan[ch].user_mode = FAN_MODE_BOOST;
			data->fan[ch].target_pwm = 0xFF;
		} else if ((flags & EC_FLAG_FAN_ENABLE) == 0) {
			data->fan[ch].user_mode = FAN_MODE_MANUAL;
			data->fan[ch].target_pwm = live_dcr;
		} else {
			data->fan[ch].user_mode = FAN_MODE_AUTO;
			data->fan[ch].target_pwm = live_dcr;
		}
	}

	asus_m7600_ec_unlock(data, &ctx);

	dev_info(dev,
		 "Detected ITE IT5125E (id=0x%04x ver=0x%02x, CTR0=0x%02x)\n",
		 chip_id, ver, ctr0);

	platform_set_drvdata(pdev, data);

	hwmon_dev = devm_hwmon_device_register_with_info(dev, DRV_NAME, data,
							 &asus_m7600_chip_info,
							 NULL);
	if (IS_ERR(hwmon_dev)) {
		ret = PTR_ERR(hwmon_dev);
		dev_err(dev, "failed to register hwmon device (%d)\n", ret);
		platform_set_drvdata(pdev, NULL);
		probe_err = ret;
		return ret;
	}

	data->reboot_nb.notifier_call = asus_m7600_reboot_notify;
	ret = devm_register_reboot_notifier(dev, &data->reboot_nb);
	if (ret) {
		dev_err(dev, "failed to register reboot notifier (%d)\n", ret);
		platform_set_drvdata(pdev, NULL);
		probe_err = ret;
		return ret;
	}

	data->panic_nb.notifier_call = asus_m7600_panic_notify;
	WRITE_ONCE(panic_variant, v);
	ret = atomic_notifier_chain_register(&panic_notifier_list,
					     &data->panic_nb);
	if (ret) {
		WRITE_ONCE(panic_variant, NULL);
		dev_err(dev, "failed to register panic notifier (%d)\n", ret);
		platform_set_drvdata(pdev, NULL);
		probe_err = ret;
		return ret;
	}

	mutex_lock(&data->lock);
	asus_m7600_sync_guard_locked(data, 0);
	mutex_unlock(&data->lock);

	return 0;
}

static void asus_m7600_remove(struct platform_device *pdev)
{
	struct asus_m7600_data *data = platform_get_drvdata(pdev);

	if (!data)
		return;

	atomic_notifier_chain_unregister(&panic_notifier_list, &data->panic_nb);
	WRITE_ONCE(panic_variant, NULL);

	mutex_lock(&data->lock);
	data->unloading = true;
	mutex_unlock(&data->lock);

	cancel_delayed_work_sync(&data->guard_work);
	asus_m7600_restore_both_auto(data, "unload");
}

static void asus_m7600_shutdown(struct platform_device *pdev)
{
	struct asus_m7600_data *data = platform_get_drvdata(pdev);

	if (!data)
		return;

	mutex_lock(&data->lock);
	data->unloading = true;
	mutex_unlock(&data->lock);

	cancel_delayed_work_sync(&data->guard_work);
	asus_m7600_restore_both_auto(data, "shutdown");
}

static int asus_m7600_suspend(struct device *dev)
{
	struct asus_m7600_data *data = dev_get_drvdata(dev);

	if (!data)
		return 0;

	mutex_lock(&data->lock);
	data->suspended = true;
	mutex_unlock(&data->lock);

	cancel_delayed_work_sync(&data->guard_work);
	asus_m7600_restore_both_auto(data, "suspend");

	return 0;
}

static int asus_m7600_resume(struct device *dev)
{
	struct asus_m7600_data *data = dev_get_drvdata(dev);
	const struct asus_m7600_variant *v;
	struct asus_m7600_lock_ctx ctx;
	u8 ecpu, egpt;
	int ch, ret;

	if (!data)
		return 0;

	v = data->variant;
	ret = asus_m7600_ec_lock(data, &ctx);
	if (ret) {
		/*
		 * Suspend already restored hardware to BIOS auto. Reset cached
		 * state to match so sysfs and userspace stay consistent.
		 */
		mutex_lock(&data->lock);
		data->suspended = false;
		data->cpu_invalid_ticks = 0;
		for (ch = 0; ch < FAN_COUNT; ch++) {
			data->fan[ch].user_mode = FAN_MODE_AUTO;
			data->fan[ch].crit_latched = false;
			data->fan[ch].rpm_mirrored = false;
		}
		cancel_delayed_work(&data->guard_work);
		mutex_unlock(&data->lock);
		dev_warn(dev,
			 "failed to lock EC on resume (%d); keeping BIOS auto state\n",
			 ret);
		return 0;
	}

	data->suspended = false;
	data->cpu_invalid_ticks = 0;
	for (ch = 0; ch < FAN_COUNT; ch++)
		data->fan[ch].rpm_mirrored = false;

	if (READ_ONCE(auto_on_resume)) {
		for (ch = 0; ch < FAN_COUNT; ch++) {
			data->fan[ch].user_mode = FAN_MODE_AUTO;
			data->fan[ch].crit_latched = false;
		}
		ec_restore_both_auto_locked(data);
		dev_info(dev, "auto_on_resume=1: keeping both fans in BIOS auto\n");
	} else {
		ecpu = ec_raw_read_u8(v, v->page_acpi, v->reg_temp_cpu);
		egpt = ec_raw_read_u8(v, v->page_acpi, v->reg_temp_gpu);

		/* CPU */
		if (ecpu > 0 && ecpu < 0x80) {
			struct asus_m7600_fan_state *fs = &data->fan[FAN_CPU];

			if ((fs->user_mode == FAN_MODE_MANUAL && ecpu >= cpu_crit_c) ||
			    (fs->crit_latched && ecpu > cpu_crit_c - EC_CRIT_HYSTERESIS_C)) {
				fs->crit_latched = true;
				ec_apply_fan_boost_locked(v, FAN_CPU);
				dev_warn(dev,
					 "resume: CPU temp %uC requires critical boost latch (crit=%dC)\n",
					 ecpu, cpu_crit_c);
			} else {
				fs->crit_latched = false;
				ec_restore_fan_user_mode_locked(data, FAN_CPU);
			}
		} else if (data->fan[FAN_CPU].crit_latched) {
			ec_apply_fan_boost_locked(v, FAN_CPU);
			dev_warn(dev,
				 "resume: ECPU invalid (0x%02x) while latched, keeping full-speed boost\n",
				 ecpu);
		} else {
			ec_restore_fan_user_mode_locked(data, FAN_CPU);
		}

		/* GPU */
		if (egpt < 0x80) {
			struct asus_m7600_fan_state *fs = &data->fan[FAN_GPU];

			if ((fs->user_mode == FAN_MODE_MANUAL && egpt > 0 && egpt >= gpu_crit_c) ||
			    (fs->crit_latched && egpt > gpu_crit_c - EC_CRIT_HYSTERESIS_C)) {
				fs->crit_latched = true;
				ec_apply_fan_boost_locked(v, FAN_GPU);
				dev_warn(dev,
					 "resume: GPU temp %uC requires critical boost latch (crit=%dC)\n",
					 egpt, gpu_crit_c);
			} else {
				fs->crit_latched = false;
				ec_restore_fan_user_mode_locked(data, FAN_GPU);
			}
		} else if (data->fan[FAN_GPU].crit_latched) {
			ec_apply_fan_boost_locked(v, FAN_GPU);
			dev_warn(dev,
				 "resume: EGPT invalid (0x%02x) while latched, keeping full-speed boost\n",
				 egpt);
		} else {
			ec_restore_fan_user_mode_locked(data, FAN_GPU);
		}

	}

	asus_m7600_sync_guard_locked(data,
				     msecs_to_jiffies(EC_GUARD_INTERVAL_MS));
	asus_m7600_ec_unlock(data, &ctx);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(asus_m7600_pm_ops,
				asus_m7600_suspend,
				asus_m7600_resume);

static struct platform_driver asus_m7600_driver = {
	.probe		= asus_m7600_probe,
	.remove		= asus_m7600_remove,
	.shutdown	= asus_m7600_shutdown,
	.driver = {
		.name	= DRV_NAME,
		.pm	= pm_sleep_ptr(&asus_m7600_pm_ops),
	},
};

static int __init asus_m7600_init(void)
{
	const struct dmi_system_id *dmi;
	const struct asus_m7600_variant *v;
	const char *bios_ver;
	int clamped;
	int ret;

	clamped = clamp(cpu_crit_c, 75, 100);
	if (clamped != cpu_crit_c) {
		pr_warn("cpu_crit_c=%d out of range [75, 100]; clamping to %d\n",
			cpu_crit_c, clamped);
		cpu_crit_c = clamped;
	}

	clamped = clamp(gpu_crit_c, 70, 95);
	if (clamped != gpu_crit_c) {
		pr_warn("gpu_crit_c=%d out of range [70, 95]; clamping to %d\n",
			gpu_crit_c, clamped);
		gpu_crit_c = clamped;
	}

	dmi = dmi_first_match(asus_m7600_dmi_table);
	if (dmi) {
		v = dmi->driver_data;
		pr_info("DMI match: %s\n", dmi->ident);
	} else {
		if (!force)
			return -ENODEV;
		v = &asus_m7600qe_variant;
		pr_warn("no DMI match; falling back to %s descriptor due to force=1\n",
			v->name);
	}

	bios_ver = dmi_get_system_info(DMI_BIOS_VERSION);
	if (!bios_ver || strcmp(bios_ver, v->verified_bios) != 0) {
		if (!force) {
			pr_warn("untested BIOS '%s' (verified on %s); refusing to load without force=1\n",
				bios_ver ? bios_ver : "<null>",
				v->verified_bios);
			return -ENODEV;
		}
		pr_warn("untested BIOS '%s' (verified on %s); continuing due to force=1\n",
			bios_ver ? bios_ver : "<null>",
			v->verified_bios);
	}

	selected_variant = v;

	ret = platform_driver_register(&asus_m7600_driver);
	if (ret)
		return ret;

	asus_m7600_pdev = platform_device_register_simple(DRV_NAME,
							  PLATFORM_DEVID_NONE,
							  NULL, 0);
	if (IS_ERR(asus_m7600_pdev)) {
		ret = PTR_ERR(asus_m7600_pdev);
		asus_m7600_pdev = NULL;
		platform_driver_unregister(&asus_m7600_driver);
		return ret;
	}

	if (!platform_get_drvdata(asus_m7600_pdev)) {
		ret = probe_err ? probe_err : -ENODEV;
		platform_device_unregister(asus_m7600_pdev);
		asus_m7600_pdev = NULL;
		platform_driver_unregister(&asus_m7600_driver);
		return ret;
	}

	return 0;
}

static void __exit asus_m7600_exit(void)
{
	if (asus_m7600_pdev) {
		platform_device_unregister(asus_m7600_pdev);
		asus_m7600_pdev = NULL;
	}
	platform_driver_unregister(&asus_m7600_driver);
}

module_init(asus_m7600_init);
module_exit(asus_m7600_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("elso");
MODULE_DESCRIPTION("ASUS Vivobook Pro 16X M7600 ITE IT5125E EC hwmon driver");
MODULE_VERSION(DRV_VERSION);
