// SPDX-License-Identifier: GPL-2.0-only
/*
 * haotian_sensors.c — Xiaomi 15 Pro (SM8750 / haotian) Unified Thermal, HWMON & GPU Telemetry
 *
 * Exposes standard Linux thermal, hwmon, and DRM GPU sysfs interfaces backed by
 * real Qualcomm SM8750 hardware telemetry:
 *   1. /sys/class/thermal/thermal_zoneN ("cpu-thermal"):
 *      Real-time max temperature across all 20 SM8750 CPU/CPUSS TSENS zones
 *      (recognized natively by GNOME Resources, fastfetch, btop, etc.).
 *   2. hwmon "coretemp":
 *      Standard Package id 0 + per-core Core 0..7 real TSENS temperatures
 *      with informative max/crit thresholds.
 *   3. hwmon "haotian_soc":
 *      Cleanly labeled per-subsystem temperatures for Xiaomi 15 Pro:
 *      CPU Package, Oryon-M Cluster, Oryon-L Prime Cluster, Adreno 830 GPU,
 *      LPDDR5X Memory, 5G Modem, Hexagon NPU, Camera ISP, Video VPU, PMIC,
 *      AOSS Base, and Battery.
 *   4. DRM GPU telemetry on /sys/class/drm/card1/device (ae01000.display-controller):
 *      - gpu_busy_percent: real Adreno 830 GMU XOCLK busy percentage via msm devfreq
 *      - mem_info_vram_used: real MSM GEM backing memory in bytes (priv->total_mem)
 *      - mem_info_vram_total: addressable UMA system memory in bytes
 *      - child hwmon "adreno830":
 *          temp1_input (real max of gpuss0..7-thermal), temp1_label/max/crit,
 *          freq1_input (real Adreno 830 GMU clock in Hz), freq1_label ("sclk")
 */

#include <linux/atomic.h>
#include <linux/devfreq.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/hwmon.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>

#include "msm_drv.h"
#include "msm_gpu.h"

struct haotian_sensor_channel {
	const char *label;
	const char *const *zones;
	size_t num_zones;
	long max_mc;
	long crit_mc;
};

static const char *const zones_cpu_all[] = {
	"cpu-0-0-0-thermal", "cpu-0-0-1-thermal",
	"cpu-0-1-0-thermal", "cpu-0-1-1-thermal",
	"cpu-0-2-0-thermal", "cpu-0-2-1-thermal",
	"cpu-0-3-0-thermal", "cpu-0-3-1-thermal",
	"cpu-0-4-0-thermal", "cpu-0-4-1-thermal",
	"cpu-0-5-0-thermal", "cpu-0-5-1-thermal",
	"cpuss-0-0-thermal", "cpuss-0-1-thermal",
	"cpu-1-0-0-thermal", "cpu-1-0-1-thermal",
	"cpu-1-1-0-thermal", "cpu-1-1-1-thermal",
	"cpuss-1-0-thermal", "cpuss-1-1-thermal",
};

static const char *const zones_oryon_m[] = {
	"cpu-0-0-0-thermal", "cpu-0-0-1-thermal",
	"cpu-0-1-0-thermal", "cpu-0-1-1-thermal",
	"cpu-0-2-0-thermal", "cpu-0-2-1-thermal",
	"cpu-0-3-0-thermal", "cpu-0-3-1-thermal",
	"cpu-0-4-0-thermal", "cpu-0-4-1-thermal",
	"cpu-0-5-0-thermal", "cpu-0-5-1-thermal",
	"cpuss-0-0-thermal", "cpuss-0-1-thermal",
};

static const char *const zones_oryon_l[] = {
	"cpu-1-0-0-thermal", "cpu-1-0-1-thermal",
	"cpu-1-1-0-thermal", "cpu-1-1-1-thermal",
	"cpuss-1-0-thermal", "cpuss-1-1-thermal",
};

static const char *const zones_core0[] = { "cpu-0-0-0-thermal", "cpu-0-0-1-thermal" };
static const char *const zones_core1[] = { "cpu-0-1-0-thermal", "cpu-0-1-1-thermal" };
static const char *const zones_core2[] = { "cpu-0-2-0-thermal", "cpu-0-2-1-thermal" };
static const char *const zones_core3[] = { "cpu-0-3-0-thermal", "cpu-0-3-1-thermal" };
static const char *const zones_core4[] = { "cpu-0-4-0-thermal", "cpu-0-4-1-thermal" };
static const char *const zones_core5[] = { "cpu-0-5-0-thermal", "cpu-0-5-1-thermal" };
static const char *const zones_core6[] = { "cpu-1-0-0-thermal", "cpu-1-0-1-thermal" };
static const char *const zones_core7[] = { "cpu-1-1-0-thermal", "cpu-1-1-1-thermal" };

static const char *const zones_gpu[] = {
	"gpuss0-thermal", "gpuss1-thermal", "gpuss2-thermal", "gpuss3-thermal",
	"gpuss4-thermal", "gpuss5-thermal", "gpuss6-thermal", "gpuss7-thermal",
};

static const char *const zones_ddr[] = { "ddr-thermal" };

static const char *const zones_modem[] = {
	"modem0-thermal", "modem1-thermal", "modem2-thermal", "modem3-thermal",
};

static const char *const zones_npu[] = {
	"nsphvx0-thermal", "nsphvx1-thermal", "nsphvx2-thermal",
	"nsphmx0-thermal", "nsphmx1-thermal", "nsphmx2-thermal", "nsphmx3-thermal",
};

static const char *const zones_camera[] = { "camera0-thermal", "camera1-thermal" };
static const char *const zones_video[] = { "video-thermal" };

static const char *const zones_pmic[] = {
	"pm8550-thermal", "pmih0108-thermal",
	"pm8550ve-d-thermal", "pm8550ve-f-thermal", "pm8550ve-g-thermal",
	"pm8550vs-j-thermal",
};

static const char *const zones_aoss[] = {
	"aoss0-thermal", "aoss1-thermal", "aoss2-thermal", "aoss3-thermal",
};

static const char *const zones_battery[] = { "bq27z561-0" };

#define CH(lbl, arr, maxv, critv) \
	{ .label = (lbl), .zones = (arr), .num_zones = ARRAY_SIZE(arr), .max_mc = (maxv), .crit_mc = (critv) }

static const struct haotian_sensor_channel coretemp_channels[] = {
	CH("Package id 0", zones_cpu_all, 85000, 105000),
	CH("Core 0",       zones_core0,   85000, 105000),
	CH("Core 1",       zones_core1,   85000, 105000),
	CH("Core 2",       zones_core2,   85000, 105000),
	CH("Core 3",       zones_core3,   85000, 105000),
	CH("Core 4",       zones_core4,   85000, 105000),
	CH("Core 5",       zones_core5,   85000, 105000),
	CH("Core 6",       zones_core6,   85000, 105000),
	CH("Core 7",       zones_core7,   85000, 105000),
};

static const struct haotian_sensor_channel soc_channels[] = {
	CH("CPU Package (SM8750)",    zones_cpu_all, 85000, 105000),
	CH("Oryon-M Cluster (CPU0-5)", zones_oryon_m, 85000, 105000),
	CH("Oryon-L Prime (CPU6-7)",  zones_oryon_l, 85000, 105000),
	CH("GPU (Adreno 830)",        zones_gpu,     85000, 105000),
	CH("Memory (LPDDR5X)",        zones_ddr,     80000,  95000),
	CH("5G Modem (SDX75)",        zones_modem,   85000, 105000),
	CH("NPU (Hexagon)",           zones_npu,     85000, 105000),
	CH("Camera ISP",              zones_camera,  85000, 105000),
	CH("Video VPU",               zones_video,   85000, 105000),
	CH("PMIC (PM8550)",           zones_pmic,    95000, 115000),
	CH("AOSS / SoC Base",         zones_aoss,    85000, 105000),
	CH("Battery (BQ27Z561)",      zones_battery, 45000,  55000),
};

static const struct haotian_sensor_channel gpu_channels[] = {
	CH("GPU (Adreno 830)", zones_gpu, 85000, 105000),
};

static int read_max_zones_temp(const char *const *zones, size_t n, int *out_temp)
{
	int max_t = INT_MIN;
	bool have = false;
	size_t i;

	for (i = 0; i < n; i++) {
		struct thermal_zone_device *tz;
		int t;

		tz = thermal_zone_get_zone_by_name(zones[i]);
		if (IS_ERR(tz))
			continue;
		if (thermal_zone_get_temp(tz, &t) == 0 && t > -40000 && t < 150000) {
			if (!have || t > max_t) {
				max_t = t;
				have = true;
			}
		}
	}

	if (!have)
		return -ENODATA;

	*out_temp = max_t;
	return 0;
}

/* -------------------------------------------------------------------------- */
/* Generic HWMON handler shared by "coretemp", "haotian_soc", and "adreno830" */
/* -------------------------------------------------------------------------- */

struct haotian_hwmon_desc {
	const struct haotian_sensor_channel *channels;
	size_t num_channels;
};

static const struct haotian_hwmon_desc coretemp_desc = {
	.channels = coretemp_channels,
	.num_channels = ARRAY_SIZE(coretemp_channels),
};

static const struct haotian_hwmon_desc soc_desc = {
	.channels = soc_channels,
	.num_channels = ARRAY_SIZE(soc_channels),
};

static const struct haotian_hwmon_desc gpu_desc = {
	.channels = gpu_channels,
	.num_channels = ARRAY_SIZE(gpu_channels),
};

static umode_t haotian_hwmon_is_visible(const void *drvdata,
					enum hwmon_sensor_types type,
					u32 attr, int channel)
{
	const struct haotian_hwmon_desc *desc = drvdata;

	if (type != hwmon_temp || channel < 0 || (size_t)channel >= desc->num_channels)
		return 0;

	switch (attr) {
	case hwmon_temp_input:
	case hwmon_temp_label:
	case hwmon_temp_max:
	case hwmon_temp_crit:
		return 0444;
	default:
		return 0;
	}
}

static int haotian_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			      u32 attr, int channel, long *val)
{
	const struct haotian_hwmon_desc *desc = dev_get_drvdata(dev);
	const struct haotian_sensor_channel *ch;
	int temp;
	int ret;

	if (type != hwmon_temp || channel < 0 || (size_t)channel >= desc->num_channels)
		return -EOPNOTSUPP;

	ch = &desc->channels[channel];
	switch (attr) {
	case hwmon_temp_input:
		ret = read_max_zones_temp(ch->zones, ch->num_zones, &temp);
		if (ret)
			return ret;
		*val = temp;
		return 0;
	case hwmon_temp_max:
		*val = ch->max_mc;
		return 0;
	case hwmon_temp_crit:
		*val = ch->crit_mc;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int haotian_hwmon_read_string(struct device *dev,
				     enum hwmon_sensor_types type,
				     u32 attr, int channel, const char **str)
{
	const struct haotian_hwmon_desc *desc = dev_get_drvdata(dev);

	if (type != hwmon_temp || attr != hwmon_temp_label ||
	    channel < 0 || (size_t)channel >= desc->num_channels)
		return -EOPNOTSUPP;

	*str = desc->channels[channel].label;
	return 0;
}

static const struct hwmon_ops haotian_hwmon_ops = {
	.is_visible = haotian_hwmon_is_visible,
	.read = haotian_hwmon_read,
	.read_string = haotian_hwmon_read_string,
};

#define TEMP_ATTRS (HWMON_T_INPUT | HWMON_T_LABEL | HWMON_T_MAX | HWMON_T_CRIT)

static const struct hwmon_channel_info *const coretemp_info[] = {
	HWMON_CHANNEL_INFO(temp,
			   TEMP_ATTRS, TEMP_ATTRS, TEMP_ATTRS,
			   TEMP_ATTRS, TEMP_ATTRS, TEMP_ATTRS,
			   TEMP_ATTRS, TEMP_ATTRS, TEMP_ATTRS),
	NULL
};

static const struct hwmon_chip_info coretemp_chip_info = {
	.ops = &haotian_hwmon_ops,
	.info = coretemp_info,
};

static const struct hwmon_channel_info *const soc_info[] = {
	HWMON_CHANNEL_INFO(temp,
			   TEMP_ATTRS, TEMP_ATTRS, TEMP_ATTRS, TEMP_ATTRS,
			   TEMP_ATTRS, TEMP_ATTRS, TEMP_ATTRS, TEMP_ATTRS,
			   TEMP_ATTRS, TEMP_ATTRS, TEMP_ATTRS, TEMP_ATTRS),
	NULL
};

static const struct hwmon_chip_info soc_chip_info = {
	.ops = &haotian_hwmon_ops,
	.info = soc_info,
};

static const struct hwmon_channel_info *const gpu_info[] = {
	HWMON_CHANNEL_INFO(temp, TEMP_ATTRS),
	NULL
};

static const struct hwmon_chip_info gpu_chip_info = {
	.ops = &haotian_hwmon_ops,
	.info = gpu_info,
};

/* -------------------------------------------------------------------------- */
/* Real Adreno 830 GPU telemetry attached to /sys/class/drm/card1/device      */
/* -------------------------------------------------------------------------- */

static struct device *g_dpu_dev;

static struct msm_drm_private *haotian_get_msm_priv(void)
{
	if (!g_dpu_dev)
		return NULL;
	return dev_get_drvdata(g_dpu_dev);
}

static unsigned long haotian_gpu_read_cur_freq(void)
{
	struct msm_drm_private *priv = haotian_get_msm_priv();
	struct msm_gpu *gpu;
	struct devfreq *df;
	unsigned long freq = 0;

	if (!priv)
		return 0;

	gpu = READ_ONCE(priv->gpu);
	if (!gpu)
		return 0;

	df = READ_ONCE(gpu->devfreq.devfreq);
	if (!df)
		return gpu->fast_rate;

	if (df->profile && df->profile->get_cur_freq &&
	    df->profile->get_cur_freq(df->dev.parent, &freq) == 0 && freq > 0)
		return freq;

	return READ_ONCE(df->previous_freq);
}

static unsigned int haotian_gpu_read_busy_percent(void)
{
	struct msm_drm_private *priv = haotian_get_msm_priv();
	struct msm_gpu *gpu;
	struct devfreq *df;
	unsigned int pct = 0;

	if (!priv)
		return 0;

	gpu = READ_ONCE(priv->gpu);
	if (!gpu)
		return 0;

	df = READ_ONCE(gpu->devfreq.devfreq);
	if (!df)
		return 0;

	/* Follow kernel lock order: devfreq->lock -> gpu->devfreq.lock */
	mutex_lock(&df->lock);
	mutex_lock(&gpu->devfreq.lock);

	if (gpu->devfreq.suspended) {
		pct = 0;
	} else {
		unsigned long busy = df->last_status.busy_time;
		unsigned long total = df->last_status.total_time;
		s64 age_ms = ktime_ms_delta(ktime_get(), gpu->devfreq.time);

		if (age_ms > 1000 && READ_ONCE(gpu->active_submits) == 0) {
			pct = 0;
		} else if (total > 0) {
			u64 val = div64_u64((u64)busy * 100ULL, (u64)total);

			pct = (val > 100ULL) ? 100U : (unsigned int)val;
		}
	}

	mutex_unlock(&gpu->devfreq.lock);
	mutex_unlock(&df->lock);

	return pct;
}

static ssize_t freq1_input_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	unsigned long freq = haotian_gpu_read_cur_freq();

	if (!freq)
		return -ENODATA;
	return sysfs_emit(buf, "%lu\n", freq);
}
static DEVICE_ATTR_RO(freq1_input);

static ssize_t freq1_label_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "sclk\n");
}
static DEVICE_ATTR_RO(freq1_label);

static struct attribute *gpu_hwmon_extra_attrs[] = {
	&dev_attr_freq1_input.attr,
	&dev_attr_freq1_label.attr,
	NULL
};
ATTRIBUTE_GROUPS(gpu_hwmon_extra);

static ssize_t gpu_busy_percent_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", haotian_gpu_read_busy_percent());
}
static DEVICE_ATTR_RO(gpu_busy_percent);

static ssize_t mem_info_vram_used_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct msm_drm_private *priv = haotian_get_msm_priv();
	s64 used = priv ? atomic64_read(&priv->total_mem) : 0;

	if (used < 0)
		used = 0;
	return sysfs_emit(buf, "%lld\n", used);
}
static DEVICE_ATTR_RO(mem_info_vram_used);

static ssize_t mem_info_vram_total_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	u64 total = (u64)totalram_pages() << PAGE_SHIFT;

	return sysfs_emit(buf, "%llu\n", total);
}
static DEVICE_ATTR_RO(mem_info_vram_total);

static struct attribute *haotian_drm_gpu_attrs[] = {
	&dev_attr_gpu_busy_percent.attr,
	&dev_attr_mem_info_vram_used.attr,
	&dev_attr_mem_info_vram_total.attr,
	NULL
};

static const struct attribute_group haotian_drm_gpu_attr_group = {
	.attrs = haotian_drm_gpu_attrs,
};

/* -------------------------------------------------------------------------- */
/* Standard "cpu-thermal" tripless thermal zone                               */
/* -------------------------------------------------------------------------- */

static int haotian_cpu_tz_get_temp(struct thermal_zone_device *tz, int *temp)
{
	return read_max_zones_temp(zones_cpu_all, ARRAY_SIZE(zones_cpu_all), temp);
}

static const struct thermal_zone_device_ops haotian_cpu_tz_ops = {
	.get_temp = haotian_cpu_tz_get_temp,
};

static struct thermal_zone_params haotian_cpu_tz_params = {
	.no_hwmon = true,
};

/* -------------------------------------------------------------------------- */
/* Module lifecycle                                                           */
/* -------------------------------------------------------------------------- */

static struct platform_device *g_pdev;
static struct device *g_hwmon_coretemp;
static struct device *g_hwmon_soc;
static struct device *g_hwmon_gpu;
static struct thermal_zone_device *g_cpu_tz;
static bool g_drm_attrs_added;

static int __init haotian_sensors_init(void)
{
	int ret;

	g_pdev = platform_device_register_simple("haotian-sensors", -1, NULL, 0);
	if (IS_ERR(g_pdev)) {
		ret = PTR_ERR(g_pdev);
		g_pdev = NULL;
		return ret;
	}

	g_hwmon_coretemp = hwmon_device_register_with_info(
		&g_pdev->dev, "coretemp", (void *)&coretemp_desc, &coretemp_chip_info, NULL);
	if (IS_ERR(g_hwmon_coretemp)) {
		ret = PTR_ERR(g_hwmon_coretemp);
		g_hwmon_coretemp = NULL;
		goto err_pdev;
	}

	g_hwmon_soc = hwmon_device_register_with_info(
		&g_pdev->dev, "haotian_soc", (void *)&soc_desc, &soc_chip_info, NULL);
	if (IS_ERR(g_hwmon_soc)) {
		ret = PTR_ERR(g_hwmon_soc);
		g_hwmon_soc = NULL;
		goto err_coretemp;
	}

	g_cpu_tz = thermal_tripless_zone_device_register(
		"cpu-thermal", NULL, &haotian_cpu_tz_ops, &haotian_cpu_tz_params);
	if (IS_ERR(g_cpu_tz)) {
		pr_warn("haotian_sensors: failed to register cpu-thermal zone: %ld\n",
			PTR_ERR(g_cpu_tz));
		g_cpu_tz = NULL;
	} else {
		thermal_zone_device_enable(g_cpu_tz);
	}

	/* Attach real Adreno 830 GPU telemetry to /sys/class/drm/card1/device */
	g_dpu_dev = bus_find_device_by_name(&platform_bus_type, NULL,
					    "ae01000.display-controller");
	if (g_dpu_dev) {
		ret = sysfs_create_group(&g_dpu_dev->kobj, &haotian_drm_gpu_attr_group);
		if (ret) {
			pr_warn("haotian_sensors: failed to add DRM GPU sysfs attrs: %d\n", ret);
		} else {
			g_drm_attrs_added = true;
		}

		g_hwmon_gpu = hwmon_device_register_with_info(
			g_dpu_dev, "adreno830", (void *)&gpu_desc,
			&gpu_chip_info, gpu_hwmon_extra_groups);
		if (IS_ERR(g_hwmon_gpu)) {
			pr_warn("haotian_sensors: failed to register adreno830 hwmon: %ld\n",
				PTR_ERR(g_hwmon_gpu));
			g_hwmon_gpu = NULL;
		}
	} else {
		pr_warn("haotian_sensors: ae01000.display-controller not found; GPU telemetry skipped\n");
	}

	pr_info("haotian_sensors: registered cpu-thermal, coretemp, haotian_soc, and Adreno 830 GPU telemetry\n");
	return 0;

err_coretemp:
	hwmon_device_unregister(g_hwmon_coretemp);
	g_hwmon_coretemp = NULL;
err_pdev:
	platform_device_unregister(g_pdev);
	g_pdev = NULL;
	return ret;
}

static void __exit haotian_sensors_exit(void)
{
	if (g_hwmon_gpu) {
		hwmon_device_unregister(g_hwmon_gpu);
		g_hwmon_gpu = NULL;
	}
	if (g_dpu_dev) {
		if (g_drm_attrs_added) {
			sysfs_remove_group(&g_dpu_dev->kobj, &haotian_drm_gpu_attr_group);
			g_drm_attrs_added = false;
		}
		put_device(g_dpu_dev);
		g_dpu_dev = NULL;
	}
	if (g_cpu_tz) {
		thermal_zone_device_unregister(g_cpu_tz);
		g_cpu_tz = NULL;
	}
	if (g_hwmon_soc) {
		hwmon_device_unregister(g_hwmon_soc);
		g_hwmon_soc = NULL;
	}
	if (g_hwmon_coretemp) {
		hwmon_device_unregister(g_hwmon_coretemp);
		g_hwmon_coretemp = NULL;
	}
	if (g_pdev) {
		platform_device_unregister(g_pdev);
		g_pdev = NULL;
	}
}

module_init(haotian_sensors_init);
module_exit(haotian_sensors_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Haotian Mainline");
MODULE_DESCRIPTION("Xiaomi 15 Pro (SM8750) unified CPU/SoC/GPU thermal, hwmon, and DRM telemetry");
