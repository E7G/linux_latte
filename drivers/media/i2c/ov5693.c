// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2013 Intel Corporation. All Rights Reserved.
 *
 * Adapted from the atomisp-ov5693 driver, with contributions from:
 *
 * Daniel Scally
 * Jean-Michel Hautbois
 * Fabian Wuthrich
 * Tsuchiya Yuto
 * Jordan Hand
 * Jake Day
 */

#include <linux/acpi.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gcd.h>
#include <linux/i2c.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/nvmem-provider.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/types.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

/* System Control */
#define OV5693_SW_RESET_REG			CCI_REG8(0x0103)
#define OV5693_SW_STREAM_REG			CCI_REG8(0x0100)
#define OV5693_START_STREAMING			0x01
#define OV5693_STOP_STREAMING			0x00
#define OV5693_SW_RESET				0x01

#define OV5693_REG_CHIP_ID			CCI_REG16(0x300a)
/* Yes, this is right. The datasheet for the OV5693 gives its ID as 0x5690 */
#define OV5693_CHIP_ID				0x5690

/* Mi Pad 2 front-camera OTP banks, from Xiaomi's Android driver. */
#define OV5693_MIPAD2_OTP_START_REG		0x3d00
#define OV5693_MIPAD2_OTP_READ_REG		0x3d81
#define OV5693_MIPAD2_OTP_BANK_REG		0x3d84
#define OV5693_MIPAD2_OTP_FRAME_OFF_REG		0x4202
#define OV5693_MIPAD2_OTP_BANKS			26
#define OV5693_MIPAD2_OTP_BANK_SIZE		16
#define OV5693_MIPAD2_OTP_SIZE \
	(OV5693_MIPAD2_OTP_BANKS * OV5693_MIPAD2_OTP_BANK_SIZE)
#define OV5693_MIPAD2_OTP_TYPE			0x3a
#define OV5693_MIPAD2_OTP_CAL_SIZE		320
#define OV5693_MIPAD2_OTP_DATA_OFFSET		(3 * OV5693_MIPAD2_OTP_BANK_SIZE)
#define OV5693_MIPAD2_OTP_DATA_SIZE		(23 * OV5693_MIPAD2_OTP_BANK_SIZE)

/* Exposure */
#define OV5693_EXPOSURE_CTRL_REG		CCI_REG24(0x3500)
#define OV5693_EXPOSURE_CTRL_MASK		GENMASK(19, 4)
#define OV5693_INTEGRATION_TIME_MARGIN		8
#define OV5693_EXPOSURE_MIN			1
#define OV5693_EXPOSURE_STEP			1

/* Analogue Gain */
#define OV5693_GAIN_CTRL_REG			CCI_REG16(0x350a)
#define OV5693_GAIN_CTRL_MASK			GENMASK(10, 4)
#define OV5693_GAIN_MIN				1
#define OV5693_GAIN_MAX				127
#define OV5693_GAIN_DEF				8
#define OV5693_GAIN_STEP			1

/* Digital Gain */
#define OV5693_MWB_RED_GAIN_REG			CCI_REG16(0x3400)
#define OV5693_MWB_GREEN_GAIN_REG		CCI_REG16(0x3402)
#define OV5693_MWB_BLUE_GAIN_REG		CCI_REG16(0x3404)
#define OV5693_MWB_GAIN_MASK			GENMASK(11, 0)
#define OV5693_MWB_GAIN_MAX			0x0fff
#define OV5693_DIGITAL_GAIN_MIN			1
#define OV5693_DIGITAL_GAIN_MAX			4095
#define OV5693_DIGITAL_GAIN_DEF			1024
#define OV5693_DIGITAL_GAIN_STEP		1
#define OV5693_COLOR_BALANCE_MIN		256
#define OV5693_COLOR_BALANCE_MAX		4095
#define OV5693_COLOR_BALANCE_UNITY		1024
#define OV5693_RED_BALANCE_DEF			1650
#define OV5693_BLUE_BALANCE_DEF			1633

/* Timing and Format */
#define OV5693_CROP_START_X_REG			CCI_REG16(0x3800)
#define OV5693_CROP_START_Y_REG			CCI_REG16(0x3802)
#define OV5693_CROP_END_X_REG			CCI_REG16(0x3804)
#define OV5693_CROP_END_Y_REG			CCI_REG16(0x3806)
#define OV5693_OUTPUT_SIZE_X_REG		CCI_REG16(0x3808)
#define OV5693_OUTPUT_SIZE_Y_REG		CCI_REG16(0x380a)

#define OV5693_TIMING_HTS_REG			CCI_REG16(0x380c)
#define OV5693_FIXED_PPL			2688U
#define OV5693_TIMING_VTS_REG			CCI_REG16(0x380e)
#define OV5693_TIMING_MAX_VTS			0xffff
#define OV5693_TIMING_MIN_VTS			0x04

#define OV5693_OFFSET_START_X_REG		CCI_REG16(0x3810)
#define OV5693_OFFSET_START_Y_REG		CCI_REG16(0x3812)

#define OV5693_SUB_INC_X_REG			CCI_REG8(0x3814)
#define OV5693_SUB_INC_Y_REG			CCI_REG8(0x3815)

#define OV5693_FORMAT1_REG			CCI_REG8(0x3820)
#define OV5693_FORMAT1_FLIP_VERT_ISP_EN		BIT(6)
#define OV5693_FORMAT1_FLIP_VERT_SENSOR_EN	BIT(1)
#define OV5693_FORMAT1_VBIN_EN			BIT(0)
#define OV5693_FORMAT2_REG			CCI_REG8(0x3821)
#define OV5693_FORMAT2_HDR_EN			BIT(7)
#define OV5693_FORMAT2_FLIP_HORZ_ISP_EN		BIT(2)
#define OV5693_FORMAT2_FLIP_HORZ_SENSOR_EN	BIT(1)
#define OV5693_FORMAT2_HBIN_EN			BIT(0)

#define OV5693_ISP_CTRL2_REG			CCI_REG8(0x5002)
#define OV5693_ISP_SCALE_ENABLE			BIT(7)

/* Pixel Array */
#define OV5693_NATIVE_WIDTH			2624
#define OV5693_NATIVE_HEIGHT			1956
#define OV5693_NATIVE_START_LEFT		0
#define OV5693_NATIVE_START_TOP			0
#define OV5693_ACTIVE_WIDTH			2592
#define OV5693_ACTIVE_HEIGHT			1944
#define OV5693_ACTIVE_START_LEFT		16
#define OV5693_ACTIVE_START_TOP			6
#define OV5693_MIN_CROP_WIDTH			2
#define OV5693_MIN_CROP_HEIGHT			2

/* Test Pattern */
#define OV5693_TEST_PATTERN_REG			CCI_REG8(0x5e00)
#define OV5693_TEST_PATTERN_ENABLE		BIT(7)
#define OV5693_TEST_PATTERN_ROLLING		BIT(6)
#define OV5693_TEST_PATTERN_RANDOM		0x01
#define OV5693_TEST_PATTERN_BARS		0x00

/* System Frequencies */
#define OV5693_XVCLK_FREQ			19200000
#define OV5693_LINK_FREQ_419_2MHZ		419200000
#define OV5693_PIXEL_RATE			167680000
#define OV5693_MIPAD2_PIXEL_RATE			160000000
#define OV5693_MIPAD2_DEFAULT_FPS		30
#define OV5693_MIPAD2_VBLANK_BINNED		16
#define OV5693_MIPAD2_VBLANK_UNBINNED		24

#define to_ov5693_sensor(x) container_of(x, struct ov5693_device, sd)

static const char * const ov5693_supply_names[] = {
	"avdd",		/* Analog power */
	"dovdd",	/* Digital I/O power */
	"dvdd",		/* Digital circuit power */
};

#define OV5693_NUM_SUPPLIES	ARRAY_SIZE(ov5693_supply_names)

struct ov5693_device {
	struct device *dev;
	struct regmap *regmap;

	/* Protect against concurrent changes to controls */
	struct mutex lock;

	struct gpio_desc *reset;
	struct gpio_desc *powerdown;
	struct regulator_bulk_data supplies[OV5693_NUM_SUPPLIES];
	struct clk *xvclk;

	/* Mi Pad 2 front-module factory calibration cache. */
	struct nvmem_device *otp_nvmem;
	struct nvmem_device *otp_cal_nvmem;
	u8 otp_data[OV5693_MIPAD2_OTP_SIZE];
	u8 otp_cal_data[OV5693_MIPAD2_OTP_CAL_SIZE];
	bool otp_cached;
	bool otp_cal_cached;
	bool streaming;
	bool needs_reinit;
	unsigned int pixel_rate;
	bool mipad2;

	struct ov5693_mode {
		struct v4l2_rect crop;
		struct v4l2_mbus_framefmt format;
		bool binning_x;
		bool binning_y;
		unsigned int inc_x_odd;
		unsigned int inc_y_odd;
		unsigned int vts;
	} mode;

	struct v4l2_subdev sd;
	struct media_pad pad;

	struct ov5693_v4l2_ctrls {
		struct v4l2_ctrl_handler handler;
		struct v4l2_ctrl *link_freq;
		struct v4l2_ctrl *pixel_rate;
		struct v4l2_ctrl *exposure;
		struct v4l2_ctrl *analogue_gain;
		struct v4l2_ctrl *digital_gain;
		struct v4l2_ctrl *red_balance;
		struct v4l2_ctrl *blue_balance;
		struct v4l2_ctrl *hflip;
		struct v4l2_ctrl *vflip;
		struct v4l2_ctrl *hblank;
		struct v4l2_ctrl *vblank;
		struct v4l2_ctrl *test_pattern;
	} ctrls;
};

static int ov5693_enable_streaming(struct ov5693_device *ov5693, bool enable);

static bool ov5693_has_mipad2_otp(struct ov5693_device *ov5693)
{
	return dmi_match(DMI_SYS_VENDOR, "Xiaomi Inc") &&
	       dmi_match(DMI_PRODUCT_NAME, "Mipad2") &&
	       ACPI_COMPANION(ov5693->dev);
}

static int ov5693_mipad2_read_otp_bank(struct ov5693_device *ov5693,
				       unsigned int bank, u8 *data)
{
	unsigned int i;
	u64 value;
	int ret = 0;

	cci_write(ov5693->regmap, CCI_REG8(OV5693_MIPAD2_OTP_BANK_REG),
		  0xc0 | bank, &ret);
	cci_write(ov5693->regmap, CCI_REG8(OV5693_MIPAD2_OTP_READ_REG), 1,
		  &ret);
	if (ret)
		return ret;

	usleep_range(5000, 6000);

	for (i = 0; i < OV5693_MIPAD2_OTP_BANK_SIZE; i++) {
		ret = cci_read(ov5693->regmap,
			       CCI_REG8(OV5693_MIPAD2_OTP_START_REG + i),
			       &value, NULL);
		if (ret)
			return ret;
		data[i] = value;
	}

	return 0;
}

static int ov5693_mipad2_fetch_otp(struct ov5693_device *ov5693)
{
	unsigned int bank;
	int frame_ret, stream_ret;
	int ret;

	if (ov5693->otp_cached)
		return 0;
	if (ov5693->streaming || ov5693->needs_reinit)
		return -EBUSY;

	/*
	 * Xiaomi's Android driver enables streaming while reading the sensor's
	 * OTP window. Do the same, but only while the V4L2 stream is idle.
	 * The caller has already runtime-resumed the sensor before taking lock.
	 */
	ret = cci_write(ov5693->regmap, CCI_REG8(OV5693_MIPAD2_OTP_FRAME_OFF_REG),
			0x00, NULL);
	if (ret)
		goto restore;

	ret = ov5693_enable_streaming(ov5693, true);
	if (ret)
		goto restore;

	for (bank = 0; bank < OV5693_MIPAD2_OTP_BANKS; bank++) {
		u8 *bank_data = &ov5693->otp_data[bank * OV5693_MIPAD2_OTP_BANK_SIZE];

		ret = ov5693_mipad2_read_otp_bank(ov5693, bank, bank_data);
		if (ret)
			break;
	}

restore:
	/* Even a failed I2C write can leave the sensor state uncertain. */
	frame_ret = cci_write(ov5693->regmap,
			     CCI_REG8(OV5693_MIPAD2_OTP_FRAME_OFF_REG),
			     0x0f, NULL);
	stream_ret = ov5693_enable_streaming(ov5693, false);
	if (frame_ret || stream_ret) {
		/* Force the normal sensor reinitialization before the next stream. */
		ov5693->needs_reinit = true;
		if (!ret)
			ret = frame_ret ?: stream_ret;
	}
	if (ret)
		return ret;

	if (ov5693->otp_data[0] != OV5693_MIPAD2_OTP_TYPE) {
		dev_err(ov5693->dev,
			"invalid Mi Pad 2 front-camera OTP type 0x%02x\n",
			ov5693->otp_data[0]);
		return -EBADMSG;
	}

	ov5693->otp_cached = true;
	dev_info(ov5693->dev,
		 "cached Mi Pad 2 front-camera OTP (%u raw banks)\n",
		 OV5693_MIPAD2_OTP_BANKS);

	return 0;
}

/*
 * Repack the Mi Pad 2 factory OTP into Xiaomi's 320-byte AtomISP layout.
 * The source layout and checksum rules match Xiaomi's Android OV5693 driver.
 */
static bool ov5693_mipad2_otp_checksum(const u8 *data, size_t size, u8 expected)
{
	u8 sum = 0;
	size_t i;

	for (i = 0; i < size; i++)
		sum = (sum + data[i]) % 255;

	return (u8)(sum + 1) == expected;
}

static bool ov5693_mipad2_otp_group_valid(const u8 *data)
{
	return (data[0] & 0xc0) == 0x40;
}

static u16 ov5693_mipad2_otp_crc16(const u8 *data, size_t size)
{
	u16 crc = 0;
	size_t i;
	int bit;

	for (i = 0; i < size; i++) {
		crc ^= data[i];
		for (bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ ((crc & 1) ? 0xa001 : 0);
	}

	return crc;
}

static int ov5693_mipad2_parse_otp(const u8 *raw, u8 *cal)
{
	const u8 *data = raw + OV5693_MIPAD2_OTP_DATA_OFFSET;
	unsigned int module_bank = 1;
	unsigned int module_offset = 0;
	unsigned int light_offset = 38;
	unsigned int light_data_offset = 38;
	unsigned int lsc_offset = 79;
	unsigned int i, j;
	u16 crc;
	u8 module;

	if (raw[0] != OV5693_MIPAD2_OTP_TYPE)
		return -EBADMSG;

	/* Android validates the metadata bank before interpreting its group flag. */
	if (!ov5693_mipad2_otp_checksum(raw + 1 * OV5693_MIPAD2_OTP_BANK_SIZE + 1,
					14, raw[1 * OV5693_MIPAD2_OTP_BANK_SIZE + 15]))
		return -EBADMSG;
	if ((raw[1 * OV5693_MIPAD2_OTP_BANK_SIZE] & 0xc0) == 0x00 ||
	    (raw[1 * OV5693_MIPAD2_OTP_BANK_SIZE] & 0xc0) == 0xc0)
		module_bank = 2;

	if (!ov5693_mipad2_otp_checksum(raw + module_bank * OV5693_MIPAD2_OTP_BANK_SIZE + 1,
					14, raw[module_bank * OV5693_MIPAD2_OTP_BANK_SIZE + 15]))
		return -EBADMSG;
	if ((raw[module_bank * OV5693_MIPAD2_OTP_BANK_SIZE] & 0xc0) != 0x40)
		return -EBADMSG;
	module = raw[module_bank * OV5693_MIPAD2_OTP_BANK_SIZE + 1];

	memset(cal, 0, OV5693_MIPAD2_OTP_CAL_SIZE);

	/* Module and light-source-1 data use one of two 19-byte groups. */
	if (!ov5693_mipad2_otp_group_valid(data))
		module_offset = 19;
	if (!ov5693_mipad2_otp_group_valid(data + module_offset) ||
	    !ov5693_mipad2_otp_checksum(data + module_offset + 1, 17,
					data[module_offset ? 37 : 18]))
		return -EBADMSG;
	/* Android skips the three-byte prefix only for the fallback group. */
	i = module_offset ? module_offset + 3 : module_offset;
	cal[0] = data[i + 1];
	cal[1] = data[i + 2];
	cal[13] = data[i + 3];
	cal[14] = data[i + 4];
	cal[16] = data[i + 5];
	cal[18] = data[i + 6];
	cal[19] = data[i + 7];
	cal[302] = data[i + 8];
	cal[303] = data[i + 9];
	cal[306] = data[i + 10];
	cal[307] = data[i + 11];
	cal[310] = data[i + 12];
	cal[311] = data[i + 13];
	cal[314] = data[i + 14];
	cal[315] = data[i + 15];

	/* Light-source-2 values are stored in a second pair of groups. */
	if (!ov5693_mipad2_otp_group_valid(data + light_offset)) {
		light_offset += 19;
		light_data_offset = light_offset + 3;
	}
	if (!ov5693_mipad2_otp_group_valid(data + light_offset) ||
	    !ov5693_mipad2_otp_checksum(data + light_offset + 1, 17,
					data[light_offset == 38 ? 56 : 75]))
		return -EBADMSG;
	i = light_data_offset;
	cal[15] = data[i + 4];
	cal[17] = data[i + 5];
	cal[304] = data[i + 8];
	cal[305] = data[i + 9];
	cal[308] = data[i + 10];
	cal[309] = data[i + 11];
	cal[312] = data[i + 12];
	cal[313] = data[i + 13];
	cal[316] = data[i + 14];
	cal[317] = data[i + 15];

	/* Android supplies a fixed AF block because this module has no AF OTP. */
	cal[2] = 1;
	cal[3] = 0;
	cal[4] = 10;
	cal[5] = 0x8a;
	cal[6] = 0x02;
	cal[7] = 0x2c;
	cal[8] = 0x01;
	cal[9] = 0x64;
	cal[10] = 0x00;
	cal[11] = 0x84;
	cal[12] = 0x03;

	if ((data[lsc_offset] & 0xf0) != 0x50 ||
	    !ov5693_mipad2_otp_checksum(data + lsc_offset + 1, 141, data[221]))
		return -EBADMSG;
	cal[20] = data[lsc_offset + 1];
	if (module == 1) {
		for (j = 0; j < 4; j++)
			for (i = 0; i < 35; i++)
				cal[21 + i + 35 * j] =
					data[lsc_offset + 1 + (j + 1) * 35 - i];
	} else {
		for (j = 0; j < 20; j++)
			for (i = 0; i < 7; i++)
				cal[21 + i + 7 * j] =
					data[lsc_offset + 1 + (j + 1) * 7 - i];
	}

	/* Second light-source grid begins at bank 17 (payload offset 224). */
	lsc_offset = 224;
	if (!ov5693_mipad2_otp_checksum(data + lsc_offset, 141, data[365]))
		return -EBADMSG;
	cal[161] = data[lsc_offset];
	if (module == 1) {
		for (j = 0; j < 4; j++)
			for (i = 0; i < 35; i++)
				cal[162 + 35 * j + i] =
					data[lsc_offset + (j + 1) * 35 - i];
	} else {
		for (j = 0; j < 20; j++)
			for (i = 0; i < 7; i++)
				cal[162 + 7 * j + i] =
					data[lsc_offset + (j + 1) * 7 - i];
	}

	crc = ov5693_mipad2_otp_crc16(cal, OV5693_MIPAD2_OTP_CAL_SIZE - 2);
	cal[OV5693_MIPAD2_OTP_CAL_SIZE - 2] = crc & 0xff;
	cal[OV5693_MIPAD2_OTP_CAL_SIZE - 1] = crc >> 8;

	return 0;
}

static int ov5693_mipad2_otp_cal_read(void *context, unsigned int offset,
				      void *val, size_t bytes)
{
	struct ov5693_device *ov5693 = context;
	int ret;

	if (offset > OV5693_MIPAD2_OTP_CAL_SIZE ||
	    bytes > OV5693_MIPAD2_OTP_CAL_SIZE - offset)
		return -EINVAL;
	if (!bytes)
		return 0;

	ret = pm_runtime_resume_and_get(ov5693->dev);
	if (ret < 0) {
		dev_err_ratelimited(ov5693->dev,
			"Mi Pad 2 calibrated OTP power-up failed: %pe\n",
			ERR_PTR(ret));
		return ret;
	}

	mutex_lock(&ov5693->lock);
	ret = ov5693_mipad2_fetch_otp(ov5693);
	if (!ret && !ov5693->otp_cal_cached) {
		ret = ov5693_mipad2_parse_otp(ov5693->otp_data,
					      ov5693->otp_cal_data);
		if (!ret)
			ov5693->otp_cal_cached = true;
	}
	if (ret)
		dev_err_ratelimited(ov5693->dev,
			"Mi Pad 2 calibrated OTP read failed: %pe\n",
			ERR_PTR(ret));
	if (!ret)
		memcpy(val, ov5693->otp_cal_data + offset, bytes);
	mutex_unlock(&ov5693->lock);

	pm_runtime_put_autosuspend(ov5693->dev);
	return ret;
}

static int ov5693_mipad2_otp_read(void *context, unsigned int offset,
				  void *val, size_t bytes)
{
	struct ov5693_device *ov5693 = context;
	int ret;

	if (offset > OV5693_MIPAD2_OTP_SIZE ||
	    bytes > OV5693_MIPAD2_OTP_SIZE - offset)
		return -EINVAL;
	if (!bytes)
		return 0;

	/*
	 * Runtime resume takes ov5693->lock, so wake the device before taking
	 * the same lock here. This avoids self-deadlock from a suspended state.
	 */
	ret = pm_runtime_resume_and_get(ov5693->dev);
	if (ret < 0) {
		dev_err_ratelimited(ov5693->dev,
			"Mi Pad 2 raw OTP power-up failed: %pe\n", ERR_PTR(ret));
		return ret;
	}

	mutex_lock(&ov5693->lock);
	ret = ov5693_mipad2_fetch_otp(ov5693);
	if (ret)
		dev_err_ratelimited(ov5693->dev,
			"Mi Pad 2 raw OTP read failed: %pe\n",
			ERR_PTR(ret));
	if (!ret)
		memcpy(val, ov5693->otp_data + offset, bytes);
	mutex_unlock(&ov5693->lock);

	pm_runtime_put_autosuspend(ov5693->dev);
	return ret;
}

static int ov5693_register_mipad2_otp(struct ov5693_device *ov5693)
{
	struct nvmem_config raw_config = {
		.dev = ov5693->dev,
		.name = "mipad2-ov5693-otp-raw",
		.id = NVMEM_DEVID_NONE,
		.type = NVMEM_TYPE_OTP,
		.read_only = true,
		.root_only = false,
		.reg_read = ov5693_mipad2_otp_read,
		.size = OV5693_MIPAD2_OTP_SIZE,
		.word_size = 1,
		.stride = 1,
		.priv = ov5693,
	};
	struct nvmem_config cal_config = {
		.dev = ov5693->dev,
		.name = "mipad2-ov5693-otp-calibrated",
		.id = NVMEM_DEVID_NONE,
		.type = NVMEM_TYPE_OTP,
		.read_only = true,
		.root_only = false,
		.reg_read = ov5693_mipad2_otp_cal_read,
		.size = OV5693_MIPAD2_OTP_CAL_SIZE,
		.word_size = 1,
		.stride = 1,
		.priv = ov5693,
	};

	if (!ov5693_has_mipad2_otp(ov5693))
		return 0;

	ov5693->otp_nvmem = devm_nvmem_register(ov5693->dev, &raw_config);
	if (IS_ERR(ov5693->otp_nvmem))
		return PTR_ERR(ov5693->otp_nvmem);

	ov5693->otp_cal_nvmem = devm_nvmem_register(ov5693->dev, &cal_config);
	return PTR_ERR_OR_ZERO(ov5693->otp_cal_nvmem);
}

static const struct cci_reg_sequence ov5693_global_regs[] = {
	{CCI_REG8(0x3016), 0xf0},
	{CCI_REG8(0x3017), 0xf0},
	{CCI_REG8(0x3018), 0xf0},
	{CCI_REG8(0x3022), 0x01},
	{CCI_REG8(0x3028), 0x44},
	{CCI_REG8(0x3098), 0x02},
	{CCI_REG8(0x3099), 0x19},
	{CCI_REG8(0x309a), 0x02},
	{CCI_REG8(0x309b), 0x01},
	{CCI_REG8(0x309c), 0x00},
	{CCI_REG8(0x30a0), 0xd2},
	{CCI_REG8(0x30a2), 0x01},
	{CCI_REG8(0x30b2), 0x00},
	{CCI_REG8(0x30b3), 0x83},
	{CCI_REG8(0x30b4), 0x03},
	{CCI_REG8(0x30b5), 0x04},
	{CCI_REG8(0x30b6), 0x01},
	{CCI_REG8(0x3080), 0x01},
	{CCI_REG8(0x3104), 0x21},
	{CCI_REG8(0x3106), 0x00},
	{CCI_REG8(0x3406), 0x01},
	{CCI_REG8(0x3503), 0x07},
	{CCI_REG8(0x350b), 0x40},
	{CCI_REG8(0x3601), 0x0a},
	{CCI_REG8(0x3602), 0x38},
	{CCI_REG8(0x3612), 0x80},
	{CCI_REG8(0x3620), 0x54},
	{CCI_REG8(0x3621), 0xc7},
	{CCI_REG8(0x3622), 0x0f},
	{CCI_REG8(0x3625), 0x10},
	{CCI_REG8(0x3630), 0x55},
	{CCI_REG8(0x3631), 0xf4},
	{CCI_REG8(0x3632), 0x00},
	{CCI_REG8(0x3633), 0x34},
	{CCI_REG8(0x3634), 0x02},
	{CCI_REG8(0x364d), 0x0d},
	{CCI_REG8(0x364f), 0xdd},
	{CCI_REG8(0x3660), 0x04},
	{CCI_REG8(0x3662), 0x10},
	{CCI_REG8(0x3663), 0xf1},
	{CCI_REG8(0x3665), 0x00},
	{CCI_REG8(0x3666), 0x20},
	{CCI_REG8(0x3667), 0x00},
	{CCI_REG8(0x366a), 0x80},
	{CCI_REG8(0x3680), 0xe0},
	{CCI_REG8(0x3681), 0x00},
	{CCI_REG8(0x3700), 0x42},
	{CCI_REG8(0x3701), 0x14},
	{CCI_REG8(0x3702), 0xa0},
	{CCI_REG8(0x3703), 0xd8},
	{CCI_REG8(0x3704), 0x78},
	{CCI_REG8(0x3705), 0x02},
	{CCI_REG8(0x370a), 0x00},
	{CCI_REG8(0x370b), 0x20},
	{CCI_REG8(0x370c), 0x0c},
	{CCI_REG8(0x370d), 0x11},
	{CCI_REG8(0x370e), 0x00},
	{CCI_REG8(0x370f), 0x40},
	{CCI_REG8(0x3710), 0x00},
	{CCI_REG8(0x371a), 0x1c},
	{CCI_REG8(0x371b), 0x05},
	{CCI_REG8(0x371c), 0x01},
	{CCI_REG8(0x371e), 0xa1},
	{CCI_REG8(0x371f), 0x0c},
	{CCI_REG8(0x3721), 0x00},
	{CCI_REG8(0x3724), 0x10},
	{CCI_REG8(0x3726), 0x00},
	{CCI_REG8(0x372a), 0x01},
	{CCI_REG8(0x3730), 0x10},
	{CCI_REG8(0x3738), 0x22},
	{CCI_REG8(0x3739), 0xe5},
	{CCI_REG8(0x373a), 0x50},
	{CCI_REG8(0x373b), 0x02},
	{CCI_REG8(0x373c), 0x41},
	{CCI_REG8(0x373f), 0x02},
	{CCI_REG8(0x3740), 0x42},
	{CCI_REG8(0x3741), 0x02},
	{CCI_REG8(0x3742), 0x18},
	{CCI_REG8(0x3743), 0x01},
	{CCI_REG8(0x3744), 0x02},
	{CCI_REG8(0x3747), 0x10},
	{CCI_REG8(0x374c), 0x04},
	{CCI_REG8(0x3751), 0xf0},
	{CCI_REG8(0x3752), 0x00},
	{CCI_REG8(0x3753), 0x00},
	{CCI_REG8(0x3754), 0xc0},
	{CCI_REG8(0x3755), 0x00},
	{CCI_REG8(0x3756), 0x1a},
	{CCI_REG8(0x3758), 0x00},
	{CCI_REG8(0x3759), 0x0f},
	{CCI_REG8(0x376b), 0x44},
	{CCI_REG8(0x375c), 0x04},
	{CCI_REG8(0x3774), 0x10},
	{CCI_REG8(0x3776), 0x00},
	{CCI_REG8(0x377f), 0x08},
	{CCI_REG8(0x3780), 0x22},
	{CCI_REG8(0x3781), 0x0c},
	{CCI_REG8(0x3784), 0x2c},
	{CCI_REG8(0x3785), 0x1e},
	{CCI_REG8(0x378f), 0xf5},
	{CCI_REG8(0x3791), 0xb0},
	{CCI_REG8(0x3795), 0x00},
	{CCI_REG8(0x3796), 0x64},
	{CCI_REG8(0x3797), 0x11},
	{CCI_REG8(0x3798), 0x30},
	{CCI_REG8(0x3799), 0x41},
	{CCI_REG8(0x379a), 0x07},
	{CCI_REG8(0x379b), 0xb0},
	{CCI_REG8(0x379c), 0x0c},
	{CCI_REG8(0x3a04), 0x06},
	{CCI_REG8(0x3a05), 0x14},
	{CCI_REG8(0x3e07), 0x20},
	{CCI_REG8(0x4000), 0x08},
	{CCI_REG8(0x4001), 0x04},
	{CCI_REG8(0x4004), 0x08},
	{CCI_REG8(0x4006), 0x20},
	{CCI_REG8(0x4008), 0x24},
	{CCI_REG8(0x4009), 0x10},
	{CCI_REG8(0x4058), 0x00},
	{CCI_REG8(0x4101), 0xb2},
	{CCI_REG8(0x4307), 0x31},
	{CCI_REG8(0x4511), 0x05},
	{CCI_REG8(0x4512), 0x01},
	{CCI_REG8(0x481f), 0x30},
	{CCI_REG8(0x4826), 0x2c},
	{CCI_REG8(0x4d02), 0xfd},
	{CCI_REG8(0x4d03), 0xf5},
	{CCI_REG8(0x4d04), 0x0c},
	{CCI_REG8(0x4d05), 0xcc},
	{CCI_REG8(0x4837), 0x0a},
	{CCI_REG8(0x5003), 0x20},
	{CCI_REG8(0x5013), 0x00},
	{CCI_REG8(0x5842), 0x01},
	{CCI_REG8(0x5843), 0x2b},
	{CCI_REG8(0x5844), 0x01},
	{CCI_REG8(0x5845), 0x92},
	{CCI_REG8(0x5846), 0x01},
	{CCI_REG8(0x5847), 0x8f},
	{CCI_REG8(0x5848), 0x01},
	{CCI_REG8(0x5849), 0x0c},
	{CCI_REG8(0x5e10), 0x0c},
	{CCI_REG8(0x3820), 0x00},
	{CCI_REG8(0x3821), 0x1e},
	{CCI_REG8(0x5041), 0x14}
};

static const struct v4l2_rect ov5693_default_crop = {
	.left = OV5693_ACTIVE_START_LEFT,
	.top = OV5693_ACTIVE_START_TOP,
	.width = OV5693_ACTIVE_WIDTH,
	.height = OV5693_ACTIVE_HEIGHT,
};

static const struct v4l2_mbus_framefmt ov5693_default_fmt = {
	.width = OV5693_ACTIVE_WIDTH,
	.height = OV5693_ACTIVE_HEIGHT,
	.code = MEDIA_BUS_FMT_SBGGR10_1X10,
};

static const s64 link_freq_menu_items[] = {
	OV5693_LINK_FREQ_419_2MHZ
};

static const char * const ov5693_test_pattern_menu[] = {
	"Disabled",
	"Random Data",
	"Colour Bars",
	"Colour Bars with Rolling Bar"
};

static const u8 ov5693_test_pattern_bits[] = {
	0,
	OV5693_TEST_PATTERN_ENABLE | OV5693_TEST_PATTERN_RANDOM,
	OV5693_TEST_PATTERN_ENABLE | OV5693_TEST_PATTERN_BARS,
	OV5693_TEST_PATTERN_ENABLE | OV5693_TEST_PATTERN_BARS |
	OV5693_TEST_PATTERN_ROLLING,
};

/* V4L2 Controls Functions */

static int ov5693_flip_vert_configure(struct ov5693_device *ov5693,
				      bool enable)
{
	u8 bits = OV5693_FORMAT1_FLIP_VERT_ISP_EN |
		  OV5693_FORMAT1_FLIP_VERT_SENSOR_EN;
	int ret;

	ret = cci_update_bits(ov5693->regmap, OV5693_FORMAT1_REG, bits,
			      enable ? bits : 0, NULL);
	if (ret)
		return ret;

	return 0;
}

static int ov5693_flip_horz_configure(struct ov5693_device *ov5693,
				      bool enable)
{
	u8 bits = OV5693_FORMAT2_FLIP_HORZ_ISP_EN |
		  OV5693_FORMAT2_FLIP_HORZ_SENSOR_EN;
	int ret;

	ret = cci_update_bits(ov5693->regmap, OV5693_FORMAT2_REG, bits,
			      enable ? bits : 0, NULL);
	if (ret)
		return ret;

	return 0;
}

static int ov5693_get_exposure(struct ov5693_device *ov5693, s32 *value)
{
	u64 exposure;
	int ret;

	ret = cci_read(ov5693->regmap, OV5693_EXPOSURE_CTRL_REG, &exposure,
		       NULL);
	if (ret)
		return ret;

	/* The lowest 4 bits are unsupported fractional bits */
	*value = exposure >> 4;

	return 0;
}

static int ov5693_exposure_configure(struct ov5693_device *ov5693,
				     u32 exposure)
{
	int ret = 0;

	exposure = (exposure << 4) & OV5693_EXPOSURE_CTRL_MASK;

	cci_write(ov5693->regmap, OV5693_EXPOSURE_CTRL_REG, exposure, &ret);

	return ret;
}

static int ov5693_get_gain(struct ov5693_device *ov5693, u32 *gain)
{
	u64 value;
	int ret;

	ret = cci_read(ov5693->regmap, OV5693_GAIN_CTRL_REG, &value, NULL);
	if (ret)
		return ret;

	/* As with exposure, the lowest 4 bits are fractional bits. */
	*gain = value >> 4;

	return ret;
}

static int ov5693_color_gain_configure(struct ov5693_device *ov5693)
{
	u32 gain = ov5693->ctrls.digital_gain->val & OV5693_MWB_GAIN_MASK;
	u32 red_gain;
	u32 blue_gain;
	int ret = 0;

	/*
	 * RED_BALANCE and BLUE_BALANCE are Q10 multipliers. Keep
	 * DIGITAL_GAIN as the common/green gain and scale R/B around it.
	 */
	red_gain = DIV_ROUND_CLOSEST(gain * ov5693->ctrls.red_balance->val,
				     OV5693_COLOR_BALANCE_UNITY);
	blue_gain = DIV_ROUND_CLOSEST(gain * ov5693->ctrls.blue_balance->val,
				      OV5693_COLOR_BALANCE_UNITY);

	cci_write(ov5693->regmap, OV5693_MWB_RED_GAIN_REG,
		  min(red_gain, (u32)OV5693_MWB_GAIN_MAX), &ret);
	cci_write(ov5693->regmap, OV5693_MWB_GREEN_GAIN_REG, gain, &ret);
	cci_write(ov5693->regmap, OV5693_MWB_BLUE_GAIN_REG,
		  min(blue_gain, (u32)OV5693_MWB_GAIN_MAX), &ret);

	return ret;
}

static int ov5693_analog_gain_configure(struct ov5693_device *ov5693, u32 gain)
{
	int ret = 0;

	gain = (gain << 4) & OV5693_GAIN_CTRL_MASK;

	cci_write(ov5693->regmap, OV5693_GAIN_CTRL_REG, gain, &ret);

	return ret;
}

static int ov5693_vts_configure(struct ov5693_device *ov5693, u32 vblank)
{
	u16 vts = ov5693->mode.format.height + vblank;
	int ret = 0;

	cci_write(ov5693->regmap, OV5693_TIMING_VTS_REG, vts, &ret);

	return ret;
}

static int ov5693_test_pattern_configure(struct ov5693_device *ov5693, u32 idx)
{
	int ret = 0;

	cci_write(ov5693->regmap, OV5693_TEST_PATTERN_REG,
		  ov5693_test_pattern_bits[idx], &ret);

	return ret;
}

/* Keep an untouched default exposure at the current frame limit.
 * Format probes may temporarily shrink the range to just a few lines;
 * leaving that clipped value as the new default makes later frames dark.
 * A manually selected exposure remains unchanged if it still fits.
 */
static void ov5693_update_exposure_range(struct ov5693_device *ov5693,
					 int exposure_max)
{
	struct v4l2_ctrl *exposure = ov5693->ctrls.exposure;
	bool follow_default = exposure->val == exposure->default_value;

	__v4l2_ctrl_modify_range(exposure, exposure->minimum, exposure_max,
				 exposure->step, exposure_max);

	if (follow_default && exposure->val != exposure_max)
		__v4l2_ctrl_s_ctrl(exposure, exposure_max);
}

static int ov5693_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ov5693_device *ov5693 =
	    container_of(ctrl->handler, struct ov5693_device, ctrls.handler);
	int ret = 0;

	/* If VBLANK is altered we need to update exposure to compensate */
	if (ctrl->id == V4L2_CID_VBLANK) {
		int exposure_max;

		exposure_max = ov5693->mode.format.height + ctrl->val -
			       OV5693_INTEGRATION_TIME_MARGIN;
		ov5693_update_exposure_range(ov5693, exposure_max);
	}

	/* Only apply changes to the controls if the device is powered up */
	/* Cache controls until an unknown hardware state is reinitialized. */
	if (ov5693->needs_reinit)
		return 0;

	if (!pm_runtime_get_if_in_use(ov5693->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = ov5693_exposure_configure(ov5693, ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = ov5693_analog_gain_configure(ov5693, ctrl->val);
		break;
	case V4L2_CID_DIGITAL_GAIN:
	case V4L2_CID_RED_BALANCE:
	case V4L2_CID_BLUE_BALANCE:
		ret = ov5693_color_gain_configure(ov5693);
		break;
	case V4L2_CID_HFLIP:
		ret = ov5693_flip_horz_configure(ov5693, !!ctrl->val);
		break;
	case V4L2_CID_VFLIP:
		ret = ov5693_flip_vert_configure(ov5693, !!ctrl->val);
		break;
	case V4L2_CID_VBLANK:
		ret = ov5693_vts_configure(ov5693, ctrl->val);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = ov5693_test_pattern_configure(ov5693, ctrl->val);
		break;
	default:
		ret = -EINVAL;
	}

	pm_runtime_put(ov5693->dev);

	return ret;
}

static int ov5693_g_volatile_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ov5693_device *ov5693 = container_of(ctrl->handler,
						    struct ov5693_device,
						    ctrls.handler);

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE_ABSOLUTE:
		return ov5693_get_exposure(ov5693, &ctrl->val);
	case V4L2_CID_AUTOGAIN:
		return ov5693_get_gain(ov5693, &ctrl->val);
	default:
		return -EINVAL;
	}
}

static const struct v4l2_ctrl_ops ov5693_ctrl_ops = {
	.s_ctrl = ov5693_s_ctrl,
	.g_volatile_ctrl = ov5693_g_volatile_ctrl
};

/* System Control Functions */

static int ov5693_mode_configure(struct ov5693_device *ov5693)
{
	const struct ov5693_mode *mode = &ov5693->mode;
	int ret = 0;

	/* Crop Start X */
	cci_write(ov5693->regmap, OV5693_CROP_START_X_REG, mode->crop.left,
		  &ret);

	/* Offset X */
	cci_write(ov5693->regmap, OV5693_OFFSET_START_X_REG, 0, &ret);

	/* Output Size X */
	cci_write(ov5693->regmap, OV5693_OUTPUT_SIZE_X_REG, mode->format.width,
		  &ret);

	/* Crop End X */
	cci_write(ov5693->regmap, OV5693_CROP_END_X_REG,
		  mode->crop.left + mode->crop.width, &ret);

	/* Horizontal Total Size */
	cci_write(ov5693->regmap, OV5693_TIMING_HTS_REG, OV5693_FIXED_PPL,
		  &ret);

	/* Crop Start Y */
	cci_write(ov5693->regmap, OV5693_CROP_START_Y_REG, mode->crop.top,
		  &ret);

	/* Offset Y */
	cci_write(ov5693->regmap, OV5693_OFFSET_START_Y_REG, 0, &ret);

	/* Output Size Y */
	cci_write(ov5693->regmap, OV5693_OUTPUT_SIZE_Y_REG, mode->format.height,
		  &ret);

	/* Crop End Y */
	cci_write(ov5693->regmap, OV5693_CROP_END_Y_REG,
		  mode->crop.top + mode->crop.height, &ret);

	/* Subsample X increase */
	cci_write(ov5693->regmap, OV5693_SUB_INC_X_REG,
		  ((mode->inc_x_odd << 4) & 0xf0) | 0x01, &ret);
	/* Subsample Y increase */
	cci_write(ov5693->regmap, OV5693_SUB_INC_Y_REG,
		  ((mode->inc_y_odd << 4) & 0xf0) | 0x01, &ret);

	/* Binning */
	cci_update_bits(ov5693->regmap, OV5693_FORMAT1_REG,
			OV5693_FORMAT1_VBIN_EN,
			mode->binning_y ? OV5693_FORMAT1_VBIN_EN : 0, &ret);

	cci_update_bits(ov5693->regmap, OV5693_FORMAT2_REG,
			OV5693_FORMAT2_HBIN_EN,
			mode->binning_x ? OV5693_FORMAT2_HBIN_EN : 0, &ret);

	return ret;
}

static int ov5693_enable_streaming(struct ov5693_device *ov5693, bool enable)
{
	int ret = 0;

	cci_write(ov5693->regmap, OV5693_SW_STREAM_REG,
		  enable ? OV5693_START_STREAMING : OV5693_STOP_STREAMING,
		  &ret);

	return ret;
}

static int ov5693_sw_reset(struct ov5693_device *ov5693)
{
	int ret = 0;

	cci_write(ov5693->regmap, OV5693_SW_RESET_REG, OV5693_SW_RESET, &ret);

	return ret;
}

static int ov5693_sensor_init(struct ov5693_device *ov5693)
{
	int ret;

	ret = ov5693_sw_reset(ov5693);
	if (ret)
		return dev_err_probe(ov5693->dev, ret,
				     "software reset error\n");

	ret = cci_multi_reg_write(ov5693->regmap, ov5693_global_regs,
				  ARRAY_SIZE(ov5693_global_regs), NULL);
	if (ret)
		return dev_err_probe(ov5693->dev, ret,
				     "global settings error\n");

	ret = ov5693_mode_configure(ov5693);
	if (ret)
		return dev_err_probe(ov5693->dev, ret,
				     "mode configure error\n");

	ret = ov5693_enable_streaming(ov5693, false);
	if (ret)
		dev_err(ov5693->dev, "stop streaming error\n");

	return ret;
}

static void ov5693_sensor_powerdown(struct ov5693_device *ov5693)
{
	gpiod_set_value_cansleep(ov5693->reset, 1);
	gpiod_set_value_cansleep(ov5693->powerdown, 1);

	regulator_bulk_disable(OV5693_NUM_SUPPLIES, ov5693->supplies);

	clk_disable_unprepare(ov5693->xvclk);
}

static int ov5693_sensor_powerup(struct ov5693_device *ov5693)
{
	int ret;

	gpiod_set_value_cansleep(ov5693->reset, 1);
	gpiod_set_value_cansleep(ov5693->powerdown, 1);

	ret = clk_prepare_enable(ov5693->xvclk);
	if (ret) {
		dev_err(ov5693->dev, "Failed to enable clk\n");
		goto fail_power;
	}

	ret = regulator_bulk_enable(OV5693_NUM_SUPPLIES, ov5693->supplies);
	if (ret) {
		dev_err(ov5693->dev, "Failed to enable regulators\n");
		goto fail_power;
	}

	gpiod_set_value_cansleep(ov5693->powerdown, 0);

	/*
	 * On Mi Pad 2 the Android MiCAM driver releases the PWDNB GPIO
	 * with DOVDD and waits before releasing XSHUTDN (reset).
	 */
	if (ov5693->mipad2)
		usleep_range(10000, 11000);

	gpiod_set_value_cansleep(ov5693->reset, 0);

	/* The factory MiCAM driver waits 30 ms before the first CCI access. */
	if (ov5693->mipad2)
		usleep_range(30000, 31000);
	else
		usleep_range(5000, 7500);

	return 0;

fail_power:
	ov5693_sensor_powerdown(ov5693);
	return ret;
}

static int __maybe_unused ov5693_sensor_suspend(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);

	ov5693_sensor_powerdown(ov5693);

	return 0;
}

static int __maybe_unused ov5693_sensor_resume(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);
	int ret;

	mutex_lock(&ov5693->lock);

	ret = ov5693_sensor_powerup(ov5693);
	if (ret)
		goto out_unlock;

	ret = ov5693_sensor_init(ov5693);
	if (ret) {
		dev_err(dev, "ov5693 sensor init failure\n");
		goto err_power;
	}

	ov5693->needs_reinit = false;
	goto out_unlock;

err_power:
	ov5693_sensor_powerdown(ov5693);
out_unlock:
	mutex_unlock(&ov5693->lock);
	return ret;
}

static int ov5693_detect(struct ov5693_device *ov5693)
{
	int ret;
	u64 id;

	ret = cci_read(ov5693->regmap, OV5693_REG_CHIP_ID, &id, NULL);
	if (ov5693->mipad2 && ret == -EREMOTEIO) {
		/* Retry one transient CCI failure without toggling the rails. */
		usleep_range(10000, 11000);
		ret = cci_read(ov5693->regmap, OV5693_REG_CHIP_ID, &id, NULL);
	}
	if (ret)
		return ret;

	if (id != OV5693_CHIP_ID)
		return dev_err_probe(ov5693->dev, -ENODEV,
				     "sensor ID mismatch. Got 0x%04llx\n", id);

	return 0;
}

/* V4L2 Framework callbacks */

static unsigned int ov5693_min_vblank_for_mode(struct ov5693_device *ov5693,
					     bool binned)
{
	if (!ov5693->mipad2)
		return OV5693_TIMING_MIN_VTS;

	/*
	 * Mi Pad 2 guard bands, not exact silicon limits. Live crop/timing
	 * tests expose no-frame boundaries below these values. Allow fast
	 * intervals above this floor; do not impose a global FPS ceiling.
	 */
	if (binned)
		return OV5693_MIPAD2_VBLANK_BINNED;

	return OV5693_MIPAD2_VBLANK_UNBINNED;
}

static unsigned int ov5693_min_vblank(struct ov5693_device *ov5693)
{
	return ov5693_min_vblank_for_mode(ov5693, ov5693->mode.binning_x &&
						ov5693->mode.binning_y);
}

static unsigned int __ov5693_calc_vts(struct ov5693_device *ov5693, u32 height)
{
	/*
	 * We need to set a sensible default VTS for whatever format height we
	 * happen to be given from set_fmt(). This function just targets
	 * an even multiple of 30fps.
	 */

	unsigned int tgt_fps, vts, min_vts;

	/* Android's tested 30fps baseline; faster modes remain selectable. */
	if (ov5693->mipad2)
		tgt_fps = OV5693_MIPAD2_DEFAULT_FPS;
	else
		tgt_fps = rounddown(ov5693->pixel_rate / OV5693_FIXED_PPL / height,
				    30);
	tgt_fps = max(tgt_fps, 30U);
	vts = ALIGN_DOWN(ov5693->pixel_rate / OV5693_FIXED_PPL / tgt_fps, 2);

	/* Tiny crops must still have valid VBLANK and exposure defaults. */
	min_vts = max_t(u32, height + ov5693_min_vblank(ov5693),
			OV5693_INTEGRATION_TIME_MARGIN + OV5693_EXPOSURE_MIN);

	return max(vts, ALIGN(min_vts, 2));
}

static struct v4l2_mbus_framefmt *
__ov5693_get_pad_format(struct ov5693_device *ov5693,
			struct v4l2_subdev_state *state,
			unsigned int pad, enum v4l2_subdev_format_whence which)
{
	switch (which) {
	case V4L2_SUBDEV_FORMAT_TRY:
		return v4l2_subdev_state_get_format(state, pad);
	case V4L2_SUBDEV_FORMAT_ACTIVE:
		return &ov5693->mode.format;
	default:
		return NULL;
	}
}

static struct v4l2_rect *
__ov5693_get_pad_crop(struct ov5693_device *ov5693,
		      struct v4l2_subdev_state *state,
		      unsigned int pad, enum v4l2_subdev_format_whence which)
{
	switch (which) {
	case V4L2_SUBDEV_FORMAT_TRY:
		return v4l2_subdev_state_get_crop(state, pad);
	case V4L2_SUBDEV_FORMAT_ACTIVE:
		return &ov5693->mode.crop;
	}

	return NULL;
}

static int ov5693_get_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *state,
			  struct v4l2_subdev_format *format)
{
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);

	if (format->pad ||
	    (format->which != V4L2_SUBDEV_FORMAT_ACTIVE &&
	     format->which != V4L2_SUBDEV_FORMAT_TRY) ||
	    (format->which == V4L2_SUBDEV_FORMAT_TRY && !state))
		return -EINVAL;

	mutex_lock(&ov5693->lock);
	format->format = *__ov5693_get_pad_format(ov5693, state,
					       format->pad, format->which);
	mutex_unlock(&ov5693->lock);

	return 0;
}

static int ov5693_set_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *state,
			  struct v4l2_subdev_format *format)
{
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);
	const struct v4l2_rect *crop;
	struct v4l2_mbus_framefmt *fmt;
	unsigned int hratio, vratio;
	unsigned int width, height;
	unsigned int hblank;
	int exposure_max;

	if (format->pad ||
	    (format->which != V4L2_SUBDEV_FORMAT_ACTIVE &&
	     format->which != V4L2_SUBDEV_FORMAT_TRY) ||
	    (format->which == V4L2_SUBDEV_FORMAT_TRY && !state))
		return -EINVAL;

	mutex_lock(&ov5693->lock);
	if (format->which == V4L2_SUBDEV_FORMAT_ACTIVE && ov5693->streaming) {
		mutex_unlock(&ov5693->lock);
		return -EBUSY;
	}

	crop = __ov5693_get_pad_crop(ov5693, state, format->pad, format->which);

	/*
	 * Align to two to simplify the binning calculations below, and clamp
	 * the requested format at the crop rectangle
	 */
	width = ALIGN(clamp_t(unsigned int, format->format.width,
			      OV5693_MIN_CROP_WIDTH, crop->width), 2);
	height = ALIGN(clamp_t(unsigned int, format->format.height,
			       OV5693_MIN_CROP_HEIGHT, crop->height), 2);

	/*
	 * We can only support setting either the dimensions of the crop rect
	 * or those dimensions binned (separately) by a factor of two.
	 */
	hratio = clamp_t(unsigned int,
			 DIV_ROUND_CLOSEST(crop->width, width), 1, 2);
	vratio = clamp_t(unsigned int,
			 DIV_ROUND_CLOSEST(crop->height, height), 1, 2);

	fmt = __ov5693_get_pad_format(ov5693, state, format->pad,
				      format->which);

	fmt->width = crop->width / hratio;
	fmt->height = crop->height / vratio;
	fmt->code = MEDIA_BUS_FMT_SBGGR10_1X10;

	format->format = *fmt;

	if (format->which == V4L2_SUBDEV_FORMAT_TRY)
		goto out_unlock;

	ov5693->mode.binning_x = hratio > 1;
	ov5693->mode.inc_x_odd = hratio > 1 ? 3 : 1;
	ov5693->mode.binning_y = vratio > 1;
	ov5693->mode.inc_y_odd = vratio > 1 ? 3 : 1;

	ov5693->mode.vts = __ov5693_calc_vts(ov5693, fmt->height);

	__v4l2_ctrl_modify_range(ov5693->ctrls.vblank,
				 ov5693_min_vblank(ov5693),
				 OV5693_TIMING_MAX_VTS - fmt->height,
				 1, ov5693->mode.vts - fmt->height);
	__v4l2_ctrl_s_ctrl(ov5693->ctrls.vblank,
			   ov5693->mode.vts - fmt->height);

	hblank = OV5693_FIXED_PPL - fmt->width;
	__v4l2_ctrl_modify_range(ov5693->ctrls.hblank, hblank, hblank, 1,
				 hblank);

	exposure_max = ov5693->mode.vts - OV5693_INTEGRATION_TIME_MARGIN;
	ov5693_update_exposure_range(ov5693, exposure_max);

out_unlock:
	mutex_unlock(&ov5693->lock);
	return 0;
}

static int ov5693_get_selection(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *state,
				struct v4l2_subdev_selection *sel)
{
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);

	if (sel->pad ||
	    (sel->which != V4L2_SUBDEV_FORMAT_ACTIVE &&
	     sel->which != V4L2_SUBDEV_FORMAT_TRY) ||
	    (sel->which == V4L2_SUBDEV_FORMAT_TRY && !state))
		return -EINVAL;

	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
		mutex_lock(&ov5693->lock);
		sel->r = *__ov5693_get_pad_crop(ov5693, state, sel->pad,
						sel->which);
		mutex_unlock(&ov5693->lock);
		break;
	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r.top = 0;
		sel->r.left = 0;
		sel->r.width = OV5693_NATIVE_WIDTH;
		sel->r.height = OV5693_NATIVE_HEIGHT;
		break;
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_CROP_DEFAULT:
		sel->r.top = OV5693_ACTIVE_START_TOP;
		sel->r.left = OV5693_ACTIVE_START_LEFT;
		sel->r.width = OV5693_ACTIVE_WIDTH;
		sel->r.height = OV5693_ACTIVE_HEIGHT;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int ov5693_set_selection(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *state,
				struct v4l2_subdev_selection *sel)
{
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);
	struct v4l2_mbus_framefmt *format;
	struct v4l2_rect *__crop;
	struct v4l2_rect rect;

	if (sel->target != V4L2_SEL_TGT_CROP || sel->pad ||
	    (sel->which != V4L2_SUBDEV_FORMAT_ACTIVE &&
	     sel->which != V4L2_SUBDEV_FORMAT_TRY) ||
	    (sel->which == V4L2_SUBDEV_FORMAT_TRY && !state))
		return -EINVAL;

	mutex_lock(&ov5693->lock);
	if (sel->which == V4L2_SUBDEV_FORMAT_ACTIVE && ov5693->streaming) {
		mutex_unlock(&ov5693->lock);
		return -EBUSY;
	}

	/*
	 * Clamp the boundaries of the crop rectangle to the size of the sensor
	 * pixel array. Align to multiples of 2 to ensure Bayer pattern isn't
	 * disrupted.
	 */
	/* Bound before ALIGN, and leave room for a non-empty rectangle. */
	rect.left = ALIGN(clamp(sel->r.left, OV5693_NATIVE_START_LEFT,
				OV5693_NATIVE_WIDTH - OV5693_MIN_CROP_WIDTH), 2);
	rect.top = ALIGN(clamp(sel->r.top, OV5693_NATIVE_START_TOP,
			       OV5693_NATIVE_HEIGHT - OV5693_MIN_CROP_HEIGHT), 2);
	rect.width = clamp_t(unsigned int, sel->r.width,
			     OV5693_MIN_CROP_WIDTH, OV5693_NATIVE_WIDTH);
	rect.height = clamp_t(unsigned int, sel->r.height,
			      OV5693_MIN_CROP_HEIGHT, OV5693_NATIVE_HEIGHT);
	rect.width = ALIGN(rect.width, 2);
	rect.height = ALIGN(rect.height, 2);

	/* Make sure the crop rectangle isn't outside the bounds of the array */
	rect.width = min_t(unsigned int, rect.width,
			   OV5693_NATIVE_WIDTH - rect.left);
	rect.height = min_t(unsigned int, rect.height,
			    OV5693_NATIVE_HEIGHT - rect.top);

	__crop = __ov5693_get_pad_crop(ov5693, state, sel->pad, sel->which);

	if (rect.width != __crop->width || rect.height != __crop->height) {
		/*
		 * Reset the output image size if the crop rectangle size has
		 * been modified.
		 */
		format = __ov5693_get_pad_format(ov5693, state, sel->pad,
						 sel->which);
		format->width = rect.width;
		format->height = rect.height;
	}

	*__crop = rect;
	sel->r = rect;

	mutex_unlock(&ov5693->lock);
	return 0;
}

static int ov5693_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);
	int ret, recovery;

	if (enable) {
		ret = pm_runtime_resume_and_get(ov5693->dev);
		if (ret)
			return ret;

		mutex_lock(&ov5693->lock);
		/* Another PM user may have kept the sensor in an unknown state. */
		if (ov5693->needs_reinit) {
			ret = ov5693_sensor_init(ov5693);
			if (!ret)
				ov5693->needs_reinit = false;
		} else {
			ret = ov5693_mode_configure(ov5693);
		}
		if (!ret)
			ret = __v4l2_ctrl_handler_setup(&ov5693->ctrls.handler);
		if (ret)
			goto err_standby;

		ret = ov5693_enable_streaming(ov5693, true);
		if (ret)
			goto err_standby;

		ov5693->streaming = true;
		mutex_unlock(&ov5693->lock);
		return 0;
	}

	mutex_lock(&ov5693->lock);
	if (!ov5693->streaming) {
		mutex_unlock(&ov5693->lock);
		return 0;
	}
	ret = ov5693_enable_streaming(ov5693, false);
	ov5693->streaming = false;
	ov5693->needs_reinit = !!ret;
	mutex_unlock(&ov5693->lock);

	/* The s_stream wrapper completes stop even on error: release our ref. */
	if (ret) {
		dev_warn(ov5693->dev, "stop failed: %d; requesting powerdown\n", ret);
		/* Runtime resume takes lock, so synchronous PM must run unlocked. */
		ret = pm_runtime_put_sync_suspend(ov5693->dev);
		if (ret && ret != -EBUSY)
			dev_warn(ov5693->dev, "stop powerdown failed: %d\n", ret);
	} else {
		pm_runtime_put(ov5693->dev);
	}
	return 0;

err_standby:
	/* A failed I2C write may still have reached the sensor. */
	ov5693->needs_reinit = true;
	recovery = ov5693_enable_streaming(ov5693, false);
	mutex_unlock(&ov5693->lock);

	if (recovery) {
		dev_warn(ov5693->dev, "start recovery failed: %d; requesting powerdown\n",
			 recovery);
		recovery = pm_runtime_put_sync_suspend(ov5693->dev);
		if (recovery < 0 && recovery != -EBUSY)
			dev_warn(ov5693->dev, "start powerdown failed: %d\n", recovery);
	} else {
		pm_runtime_put(ov5693->dev);
	}

	return ret;
}

static int ov5693_get_frame_interval_range(struct v4l2_subdev *sd,
					   struct v4l2_subdev_state *state,
					   u32 pad, u32 stream,
					   struct v4l2_frmival_stepwise *range)
{
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);
	const struct v4l2_mbus_framefmt *fmt;
	const struct v4l2_rect *crop;
	unsigned int min_vts;
	bool binned;

	if (!state || pad || stream)
		return -EINVAL;

	fmt = v4l2_subdev_state_get_format(state, pad);
	crop = v4l2_subdev_state_get_crop(state, pad);
	if (!fmt->width || !fmt->height)
		return -EINVAL;

	/* TRY stores the result of the independent horizontal/vertical binning. */
	binned = fmt->width < crop->width && fmt->height < crop->height;
	min_vts = fmt->height + ov5693_min_vblank_for_mode(ov5693, binned);

	range->min = (struct v4l2_fract) {
		.numerator = OV5693_FIXED_PPL * min_vts,
		.denominator = ov5693->pixel_rate,
	};
	range->max = (struct v4l2_fract) {
		.numerator = OV5693_FIXED_PPL * OV5693_TIMING_MAX_VTS,
		.denominator = ov5693->pixel_rate,
	};
	range->step = (struct v4l2_fract) {
		.numerator = OV5693_FIXED_PPL,
		.denominator = ov5693->pixel_rate,
	};

	return 0;
}

static int ov5693_get_frame_interval(struct v4l2_subdev *sd,
				     struct v4l2_subdev_state *sd_state,
				     struct v4l2_subdev_frame_interval *interval)
{
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);
	unsigned int frame_size;
	unsigned int divisor;

	if (interval->which != V4L2_SUBDEV_FORMAT_ACTIVE || interval->pad)
		return -EINVAL;

	mutex_lock(&ov5693->lock);
	frame_size = OV5693_FIXED_PPL *
		(ov5693->mode.format.height + ov5693->ctrls.vblank->val);
	divisor = gcd(frame_size, ov5693->pixel_rate);
	interval->interval.numerator = frame_size / divisor;
	interval->interval.denominator = ov5693->pixel_rate / divisor;
	mutex_unlock(&ov5693->lock);

	return 0;
}

static int ov5693_set_frame_interval(struct v4l2_subdev *sd,
				     struct v4l2_subdev_state *sd_state,
				     struct v4l2_subdev_frame_interval *interval)
{
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);
	struct v4l2_ctrl *vblank = ov5693->ctrls.vblank;
	u64 numerator, denominator, lines;
	unsigned int height;
	int ret;

	if (interval->which != V4L2_SUBDEV_FORMAT_ACTIVE || interval->pad)
		return -EINVAL;

	mutex_lock(&ov5693->lock);
	height = ov5693->mode.format.height;
	if (!interval->interval.numerator || !interval->interval.denominator) {
		lines = height + vblank->default_value;
	} else {
		numerator = (u64)ov5693->pixel_rate * interval->interval.numerator;
		denominator = (u64)OV5693_FIXED_PPL * interval->interval.denominator;
		lines = div64_u64(numerator + denominator / 2, denominator);
		lines = clamp_t(u64, lines, height + vblank->minimum,
				height + vblank->maximum);
	}

	ret = __v4l2_ctrl_s_ctrl(vblank, lines - height);
	mutex_unlock(&ov5693->lock);
	if (ret)
		return ret;

	return ov5693_get_frame_interval(sd, sd_state, interval);
}

static int ov5693_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	/* Only a single mbus format is supported */
	if (code->index > 0)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SBGGR10_1X10;
	return 0;
}

static int ov5693_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);
	struct v4l2_rect *__crop;

	if (fse->index > 1 || fse->code != MEDIA_BUS_FMT_SBGGR10_1X10 ||
	    fse->pad ||
	    (fse->which != V4L2_SUBDEV_FORMAT_ACTIVE &&
	     fse->which != V4L2_SUBDEV_FORMAT_TRY) ||
	    (fse->which == V4L2_SUBDEV_FORMAT_TRY && !state))
		return -EINVAL;

	mutex_lock(&ov5693->lock);
	__crop = __ov5693_get_pad_crop(ov5693, state, fse->pad, fse->which);
	if (!__crop) {
		mutex_unlock(&ov5693->lock);
		return -EINVAL;
	}

	fse->min_width = __crop->width / (fse->index + 1);
	fse->min_height = __crop->height / (fse->index + 1);
	fse->max_width = fse->min_width;
	fse->max_height = fse->min_height;
	mutex_unlock(&ov5693->lock);

	return 0;
}

static const struct v4l2_subdev_video_ops ov5693_video_ops = {
	.s_stream = ov5693_s_stream,
};

static const struct v4l2_subdev_pad_ops ov5693_pad_ops = {
	.enum_mbus_code = ov5693_enum_mbus_code,
	.enum_frame_size = ov5693_enum_frame_size,
	.get_fmt = ov5693_get_fmt,
	.set_fmt = ov5693_set_fmt,
	.get_selection = ov5693_get_selection,
	.set_selection = ov5693_set_selection,
	.get_frame_interval = ov5693_get_frame_interval,
	.get_frame_interval_range = ov5693_get_frame_interval_range,
	.set_frame_interval = ov5693_set_frame_interval,
};

/* Legacy ACTIVE state stays private; each TRY state starts from a snapshot. */
static int ov5693_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);

	mutex_lock(&ov5693->lock);
	*v4l2_subdev_state_get_crop(state, 0) = ov5693->mode.crop;
	*v4l2_subdev_state_get_format(state, 0) = ov5693->mode.format;
	mutex_unlock(&ov5693->lock);

	return 0;
}

static const struct v4l2_subdev_internal_ops ov5693_internal_ops = {
	.init_state = ov5693_init_state,
};

static const struct v4l2_subdev_ops ov5693_ops = {
	.video = &ov5693_video_ops,
	.pad = &ov5693_pad_ops,
};

/* Sensor and Driver Configuration Functions */

static int ov5693_init_controls(struct ov5693_device *ov5693)
{
	const struct v4l2_ctrl_ops *ops = &ov5693_ctrl_ops;
	struct ov5693_v4l2_ctrls *ctrls = &ov5693->ctrls;
	struct v4l2_fwnode_device_properties props;
	int vblank_max, vblank_def;
	int exposure_max;
	int hblank;
	int ret;

	ret = v4l2_ctrl_handler_init(&ctrls->handler, 14);
	if (ret)
		return ret;

	/* link freq */
	ctrls->link_freq = v4l2_ctrl_new_int_menu(&ctrls->handler,
						  NULL, V4L2_CID_LINK_FREQ,
						  0, 0, link_freq_menu_items);
	if (ctrls->link_freq)
		ctrls->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	/* pixel rate */
	ctrls->pixel_rate = v4l2_ctrl_new_std(&ctrls->handler, NULL,
					      V4L2_CID_PIXEL_RATE, 0,
					      ov5693->pixel_rate, 1,
					      ov5693->pixel_rate);

	/* Exposure */
	exposure_max = ov5693->mode.vts - OV5693_INTEGRATION_TIME_MARGIN;
	ctrls->exposure = v4l2_ctrl_new_std(&ctrls->handler, ops,
					    V4L2_CID_EXPOSURE,
					    OV5693_EXPOSURE_MIN, exposure_max,
					    OV5693_EXPOSURE_STEP, exposure_max);

	/* Gain */
	ctrls->analogue_gain = v4l2_ctrl_new_std(&ctrls->handler,
						 ops, V4L2_CID_ANALOGUE_GAIN,
						 OV5693_GAIN_MIN,
						 OV5693_GAIN_MAX,
						 OV5693_GAIN_STEP,
						 OV5693_GAIN_DEF);

	ctrls->digital_gain = v4l2_ctrl_new_std(&ctrls->handler, ops,
						V4L2_CID_DIGITAL_GAIN,
						OV5693_DIGITAL_GAIN_MIN,
						OV5693_DIGITAL_GAIN_MAX,
						OV5693_DIGITAL_GAIN_STEP,
						OV5693_DIGITAL_GAIN_DEF);

	ctrls->red_balance = v4l2_ctrl_new_std(&ctrls->handler, ops,
					      V4L2_CID_RED_BALANCE,
					      OV5693_COLOR_BALANCE_MIN,
					      OV5693_COLOR_BALANCE_MAX, 1,
					      OV5693_RED_BALANCE_DEF);
	ctrls->blue_balance = v4l2_ctrl_new_std(&ctrls->handler, ops,
					       V4L2_CID_BLUE_BALANCE,
					       OV5693_COLOR_BALANCE_MIN,
					       OV5693_COLOR_BALANCE_MAX, 1,
					       OV5693_BLUE_BALANCE_DEF);

	/* Flip */
	ctrls->hflip = v4l2_ctrl_new_std(&ctrls->handler, ops,
					 V4L2_CID_HFLIP, 0, 1, 1, 0);

	ctrls->vflip = v4l2_ctrl_new_std(&ctrls->handler, ops,
					 V4L2_CID_VFLIP, 0, 1, 1, 0);

	hblank = OV5693_FIXED_PPL - ov5693->mode.format.width;
	ctrls->hblank = v4l2_ctrl_new_std(&ctrls->handler, ops,
					  V4L2_CID_HBLANK, hblank,
					  hblank, 1, hblank);

	if (ctrls->hblank)
		ctrls->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	vblank_max = OV5693_TIMING_MAX_VTS - ov5693->mode.format.height;
	vblank_def = ov5693->mode.vts - ov5693->mode.format.height;
	ctrls->vblank = v4l2_ctrl_new_std(&ctrls->handler, ops,
					  V4L2_CID_VBLANK,
					  ov5693_min_vblank(ov5693),
					  vblank_max, 1, vblank_def);

	ctrls->test_pattern = v4l2_ctrl_new_std_menu_items(
					&ctrls->handler, ops,
					V4L2_CID_TEST_PATTERN,
					ARRAY_SIZE(ov5693_test_pattern_menu) - 1,
					0, 0, ov5693_test_pattern_menu);

	if (ctrls->handler.error) {
		dev_err(ov5693->dev, "Error initialising v4l2 ctrls\n");
		ret = ctrls->handler.error;
		goto err_free_handler;
	}

	/* set properties from fwnode (e.g. rotation, orientation) */
	ret = v4l2_fwnode_device_parse(ov5693->dev, &props);
	if (ret)
		goto err_free_handler;

	ret = v4l2_ctrl_new_fwnode_properties(&ctrls->handler, ops,
					      &props);
	if (ret)
		goto err_free_handler;

	/* Use same lock for controls as for everything else. */
	ctrls->handler.lock = &ov5693->lock;
	ov5693->sd.ctrl_handler = &ctrls->handler;

	return 0;

err_free_handler:
	v4l2_ctrl_handler_free(&ctrls->handler);
	return ret;
}

static int ov5693_configure_gpios(struct ov5693_device *ov5693)
{
	ov5693->reset = devm_gpiod_get_optional(ov5693->dev, "reset",
						GPIOD_OUT_HIGH);
	if (IS_ERR(ov5693->reset)) {
		dev_err(ov5693->dev, "Error fetching reset GPIO\n");
		return PTR_ERR(ov5693->reset);
	}

	ov5693->powerdown = devm_gpiod_get_optional(ov5693->dev, "powerdown",
						    GPIOD_OUT_HIGH);
	if (IS_ERR(ov5693->powerdown)) {
		dev_err(ov5693->dev, "Error fetching powerdown GPIO\n");
		return PTR_ERR(ov5693->powerdown);
	}

	return 0;
}

static int ov5693_get_regulators(struct ov5693_device *ov5693)
{
	unsigned int i;

	for (i = 0; i < OV5693_NUM_SUPPLIES; i++)
		ov5693->supplies[i].supply = ov5693_supply_names[i];

	return devm_regulator_bulk_get(ov5693->dev, OV5693_NUM_SUPPLIES,
				       ov5693->supplies);
}

static int ov5693_check_hwcfg(struct ov5693_device *ov5693)
{
	struct fwnode_handle *fwnode = dev_fwnode(ov5693->dev);
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	struct fwnode_handle *endpoint;
	unsigned int i;
	int ret;

	/*
	 * Sometimes the fwnode graph is initialized by the bridge driver
	 * Bridge drivers doing this may also add GPIO mappings, wait for this.
	 */
	endpoint = fwnode_graph_get_next_endpoint(fwnode, NULL);
	if (!endpoint)
		return dev_err_probe(ov5693->dev, -EPROBE_DEFER,
				     "waiting for fwnode graph endpoint\n");

	ret = v4l2_fwnode_endpoint_alloc_parse(endpoint, &bus_cfg);
	fwnode_handle_put(endpoint);
	if (ret)
		return ret;

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != 2) {
		dev_err(ov5693->dev, "only a 2-lane CSI2 config is supported");
		ret = -EINVAL;
		goto out_free_bus_cfg;
	}

	if (!bus_cfg.nr_of_link_frequencies) {
		dev_err(ov5693->dev, "no link frequencies defined\n");
		ret = -EINVAL;
		goto out_free_bus_cfg;
	}

	for (i = 0; i < bus_cfg.nr_of_link_frequencies; i++)
		if (bus_cfg.link_frequencies[i] == OV5693_LINK_FREQ_419_2MHZ)
			break;

	if (i == bus_cfg.nr_of_link_frequencies) {
		dev_err(ov5693->dev, "supported link freq %ull not found\n",
			OV5693_LINK_FREQ_419_2MHZ);
		ret = -EINVAL;
		goto out_free_bus_cfg;
	}

out_free_bus_cfg:
	v4l2_fwnode_endpoint_free(&bus_cfg);

	return ret;
}

static int ov5693_probe(struct i2c_client *client)
{
	struct ov5693_device *ov5693;
	u32 xvclk_rate;
	int ret = 0;

	ov5693 = devm_kzalloc(&client->dev, sizeof(*ov5693), GFP_KERNEL);
	if (!ov5693)
		return -ENOMEM;

	ov5693->dev = &client->dev;

	/*
	 * Mi Pad 2 Android modes use a 160 MHz timing pixel clock. PLL3
	 * timing registers are unchanged here; the 419.2 MHz MIPI link
	 * belongs to the separate PLL1 transport path. Deriving frame
	 * periods from transport bandwidth overstates cadence by 4.8%.
	 * Keep other boards' historical rate and all PLL/link settings.
	 */
	ov5693->mipad2 = ov5693_has_mipad2_otp(ov5693);
	ov5693->pixel_rate = ov5693->mipad2 ?
		OV5693_MIPAD2_PIXEL_RATE : OV5693_PIXEL_RATE;

	ov5693->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(ov5693->regmap))
		return PTR_ERR(ov5693->regmap);

	ret = ov5693_check_hwcfg(ov5693);
	if (ret)
		return ret;

	mutex_init(&ov5693->lock);

	v4l2_i2c_subdev_init(&ov5693->sd, client, &ov5693_ops);
	ov5693->sd.internal_ops = &ov5693_internal_ops;

	ov5693->xvclk = devm_v4l2_sensor_clk_get(&client->dev, "xvclk");
	if (IS_ERR(ov5693->xvclk))
		return dev_err_probe(&client->dev, PTR_ERR(ov5693->xvclk),
				     "failed to get xvclk: %pe\n",
				     ov5693->xvclk);

	xvclk_rate = clk_get_rate(ov5693->xvclk);
	if (xvclk_rate != OV5693_XVCLK_FREQ)
		dev_warn(&client->dev, "Found clk freq %u, expected %u\n",
			 xvclk_rate, OV5693_XVCLK_FREQ);

	ret = ov5693_configure_gpios(ov5693);
	if (ret)
		return ret;

	ret = ov5693_get_regulators(ov5693);
	if (ret)
		return dev_err_probe(&client->dev, ret,
				     "Error fetching regulators\n");

	ov5693->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE |
			    V4L2_SUBDEV_FL_HAS_EVENTS;
	ov5693->pad.flags = MEDIA_PAD_FL_SOURCE;
	ov5693->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;

	ov5693->mode.crop = ov5693_default_crop;
	ov5693->mode.format = ov5693_default_fmt;
	ov5693->mode.vts = __ov5693_calc_vts(ov5693, ov5693->mode.format.height);

	ret = ov5693_init_controls(ov5693);
	if (ret)
		return ret;

	ret = media_entity_pads_init(&ov5693->sd.entity, 1, &ov5693->pad);
	if (ret)
		goto err_ctrl_handler_free;

	/*
	 * We need the driver to work in the event that pm runtime is disable in
	 * the kernel, so power up and verify the chip now. In the event that
	 * runtime pm is disabled this will leave the chip on, so that streaming
	 * will work.
	 */

	ret = ov5693_sensor_powerup(ov5693);
	if (ret)
		goto err_media_entity_cleanup;

	ret = ov5693_detect(ov5693);
	if (ret)
		goto err_powerdown;

	pm_runtime_set_active(&client->dev);
	pm_runtime_get_noresume(&client->dev);
	pm_runtime_enable(&client->dev);

	ret = ov5693_register_mipad2_otp(ov5693);
	if (ret)
		goto err_pm_runtime;

	ret = v4l2_async_register_subdev_sensor(&ov5693->sd);
	if (ret) {
		dev_err(&client->dev, "failed to register V4L2 subdev: %d",
			ret);
		goto err_pm_runtime;
	}

	pm_runtime_set_autosuspend_delay(&client->dev, 1000);
	pm_runtime_use_autosuspend(&client->dev);
	pm_runtime_put_autosuspend(&client->dev);

	return ret;

err_pm_runtime:
	pm_runtime_disable(&client->dev);
	pm_runtime_put_noidle(&client->dev);
err_powerdown:
	ov5693_sensor_powerdown(ov5693);
err_media_entity_cleanup:
	media_entity_cleanup(&ov5693->sd.entity);
err_ctrl_handler_free:
	v4l2_ctrl_handler_free(&ov5693->ctrls.handler);

	return ret;
}

static void ov5693_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ov5693_device *ov5693 = to_ov5693_sensor(sd);

	v4l2_async_unregister_subdev(sd);
	media_entity_cleanup(&ov5693->sd.entity);
	v4l2_ctrl_handler_free(&ov5693->ctrls.handler);
	mutex_destroy(&ov5693->lock);

	/*
	 * Disable runtime PM. In case runtime PM is disabled in the kernel,
	 * make sure to turn power off manually.
	 */
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		ov5693_sensor_powerdown(ov5693);
	pm_runtime_set_suspended(&client->dev);
}

static const struct dev_pm_ops ov5693_pm_ops = {
	SET_RUNTIME_PM_OPS(ov5693_sensor_suspend, ov5693_sensor_resume, NULL)
};

static const struct acpi_device_id ov5693_acpi_match[] = {
	{"INT33BE"},
	{},
};
MODULE_DEVICE_TABLE(acpi, ov5693_acpi_match);

static const struct of_device_id ov5693_of_match[] = {
	{ .compatible = "ovti,ov5693", },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, ov5693_of_match);

static struct i2c_driver ov5693_driver = {
	.driver = {
		.name = "ov5693",
		.acpi_match_table = ov5693_acpi_match,
		.of_match_table = ov5693_of_match,
		.pm = &ov5693_pm_ops,
	},
	.probe = ov5693_probe,
	.remove = ov5693_remove,
};
module_i2c_driver(ov5693_driver);

MODULE_DESCRIPTION("A low-level driver for OmniVision 5693 sensors");
MODULE_LICENSE("GPL");
