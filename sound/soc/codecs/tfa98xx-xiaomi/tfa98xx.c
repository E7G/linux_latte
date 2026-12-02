/*
 * Copyright (C) NXP Semiconductors (PLMA)
 * Copyright (C) 2016 XiaoMi, Inc.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#define pr_fmt(fmt) "tfa98xx: %s: " fmt, __func__
#include <linux/cdev.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/slab.h>
#include <linux/regmap.h>
#include <linux/acpi.h>
#include <sound/tfa98xx.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/initval.h>
#include <sound/tlv.h>
#include <linux/firmware.h>

#include "tfa98xx-core.h"
#include "tfa98xx-regs.h"
#include "tfa_container.h"
#include "tfa_dsp.h"

#define I2C_RETRY_DELAY		5 /* ms */
#define I2C_RETRIES		5
#define PLL_SYNC_RETRIES	10
#define MTPB_RETRIES		5

/* SNDRV_PCM_RATE_KNOT -> 12000, 24000 Hz, limit with constraint list */
#define TFA98XX_RATES (SNDRV_PCM_RATE_8000_48000 | SNDRV_PCM_RATE_KNOT)
#define TFA98XX_FORMATS	(SNDRV_PCM_FMTBIT_S16_LE)

static bool defer_dsp_start = true;
module_param(defer_dsp_start, bool, 0644);
MODULE_PARM_DESC(defer_dsp_start,
		 "defer CoolFlux DSP start for safe probe/bring-up");

#define TFA98XX_STATUS_UP_MASK	(TFA98XX_STATUSREG_PLLS | \
				 TFA98XX_STATUSREG_CLKS | \
				 TFA98XX_STATUSREG_VDDS | \
				 TFA98XX_STATUSREG_AREFS)

/*
 * I2C Read/Write Functions
 */

int tfa98xx_i2c_read(struct i2c_client *tfa98xx_client,	u8 reg, u8 *value,
		     int len)
{
	int err;
	int tries = 0;

	struct i2c_msg msgs[] = {
		{
			.addr = tfa98xx_client->addr,
			.flags = 0,
			.len = 1,
			.buf = &reg,
		},
		{
			.addr = tfa98xx_client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = value,
		},
	};

	do {
		err = i2c_transfer(tfa98xx_client->adapter, msgs,
							ARRAY_SIZE(msgs));
		if (err != ARRAY_SIZE(msgs))
			msleep_interruptible(I2C_RETRY_DELAY);
	} while ((err != ARRAY_SIZE(msgs)) && (++tries < I2C_RETRIES));

	if (err != ARRAY_SIZE(msgs)) {
		dev_err(&tfa98xx_client->dev, "read transfer error %d\n" , err);
		err = -EIO;
	} else {
		err = 0;
	}

	return err;
}

/* Protect MTP keys, controller and shadow registers from host-side writes. */
static bool tfa98xx_writeable_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case TFA98XX_MTPKEY2_REG:
	case 0x60 ... TFA98XX_KEY1_PROTECTED_MTP_CTRL_REG3:
	case TFA98XX_MTP ... TFA98XX_MTPF:
		return false;
	default:
		return reg <= TFA98XX_MAX_REGISTER;
	}
}

static bool tfa98xx_raw_writeable(const u8 *data, unsigned int count)
{
	unsigned int reg;

	if (count < 2)
		return false;

	reg = *data;
	for (count--; count; reg++, count -= 2) {
		if (!tfa98xx_writeable_reg(NULL, reg))
			return false;
		/* The CoolFlux data port streams bytes, not register words. */
		if (reg == TFA98XX_CF_MEM)
			return true;
		if (count < 2)
			return false;
	}

	return true;
}

int tfa98xx_bulk_write_raw(struct snd_soc_component *component, const u8 *data,
				u8 count)
{
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(component);
	int ret;

	if (!tfa98xx_raw_writeable(data, count))
		return -EACCES;

	ret = i2c_master_send(tfa98xx->i2c, data, count);
	if (ret == count) {
		return 0;
	} else if (ret < 0) {
		pr_err("Error I2C send %d\n", ret);
		return ret;
	} else {
		pr_err("Error I2C send size mismatch %d\n", ret);
		return -EIO;
	}
}

static void tfa98xx_monitor(struct work_struct *work)
{
	struct tfa98xx *tfa98xx = container_of(work, struct tfa98xx,
						delay_work.work);
	unsigned long next_delay = HZ;
	u16 val;
	u16 ready = TFA98XX_STATUSREG_PLLS_MSK |
		    TFA98XX_STATUSREG_AREFS_MSK;

	if (!READ_ONCE(tfa98xx->monitor_status))
		return;

	mutex_lock(&tfa98xx->dsp_init_lock);
	if (!READ_ONCE(tfa98xx->monitor_status) ||
	    tfa98xx->dsp_init == TFA98XX_DSP_INIT_NO_CALIBRATION) {
		mutex_unlock(&tfa98xx->dsp_init_lock);
		return;
	}
	val = snd_soc_component_read(tfa98xx->component, TFA98XX_STATUSREG);

	if (!defer_dsp_start && tfa98xx->desired_running) {
		if (tfa98xx->dsp_init != TFA98XX_DSP_INIT_DONE) {
			/*
			 * Follow the Xiaomi/NXP factory startup order.  The factory
			 * tfa98xx_startup() writes the container register setup first,
			 * clears PWDN, waits for AREF/PLL, then brings up CoolFlux.
			 * Waiting for PLLS/AREFS here while the chip is still in PWDN
			 * deadlocks startup.
			 */
			queue_work(tfa98xx->tfa98xx_wq, &tfa98xx->init_work);
			next_delay = HZ;
		} else if ((val & ready) != ready) {
			/*
			 * Speaker route may stay selected while PipeWire is idle.
			 * Power down when AIF2 clocks disappear, but retain
			 * desired_running so playback can wake the amp again.
			 */
			tfa98xx_dsp_stop(tfa98xx);
			tfa98xx->dsp_init = TFA98XX_DSP_INIT_PENDING;
			next_delay = msecs_to_jiffies(100);
		} else if ((TFA98XX_STATUSREG_ACS & val) ||
			   (TFA98XX_STATUSREG_WDS & val)) {
			tfa98xx->dsp_init = TFA98XX_DSP_INIT_RECOVER;

			if (TFA98XX_STATUSREG_ACS & val)
				dev_warn(&tfa98xx->i2c->dev, "DSP recovery: ACS set\n");
			if (TFA98XX_STATUSREG_WDS & val)
				dev_warn(&tfa98xx->i2c->dev, "DSP recovery: WDS set\n");

			if ((val & TFA98XX_STATUS_UP_MASK) == TFA98XX_STATUS_UP_MASK)
				queue_work(tfa98xx->tfa98xx_wq, &tfa98xx->init_work);
		}
	}

	mutex_unlock(&tfa98xx->dsp_init_lock);

	if (READ_ONCE(tfa98xx->monitor_status))
		queue_delayed_work(tfa98xx->tfa98xx_wq,
				   &tfa98xx->delay_work, next_delay);
}

static void tfa98xx_dsp_init(struct work_struct *work)
{
	struct tfa98xx *tfa98xx = container_of(work, struct tfa98xx, init_work);

	if (defer_dsp_start) {
		dev_info(&tfa98xx->i2c->dev,
			 "DSP start deferred (safe probe mode)\n");
		return;
	}

	mutex_lock(&tfa98xx->dsp_init_lock);

	/* A queued request may outlive its route or failed calibration check. */
	if (!tfa98xx->desired_running ||
	    !READ_ONCE(tfa98xx->monitor_status) ||
	    tfa98xx->dsp_init == TFA98XX_DSP_INIT_NO_CALIBRATION) {
		mutex_unlock(&tfa98xx->dsp_init_lock);
		return;
	}

	pr_debug("profile %d, vstep %d\n", tfa98xx->profile_ctl,
		 tfa98xx->vstep_ctl);

	/* start the DSP using the latest profile / vstep */
	{
		int ret;
		u16 status, sysctrl, cfstatus;

		ret = tfa98xx_dsp_start(tfa98xx, tfa98xx->profile_ctl,
				      tfa98xx->vstep_ctl);
		if (!ret)
			tfa98xx->dsp_init = TFA98XX_DSP_INIT_DONE;
		else if (ret == -ENODATA)
			/* Retrying cannot create stored calibration. */
			tfa98xx->dsp_init = TFA98XX_DSP_INIT_NO_CALIBRATION;
		else
			tfa98xx->dsp_init = TFA98XX_DSP_INIT_FAIL;

		status = snd_soc_component_read(tfa98xx->component, TFA98XX_STATUSREG);
		sysctrl = snd_soc_component_read(tfa98xx->component, TFA98XX_SYS_CTRL);
		cfstatus = snd_soc_component_read(tfa98xx->component, TFA98XX_CF_STATUS);
		dev_info(&tfa98xx->i2c->dev,
			 "factory DSP init ret=%d profile=%d vstep=%d status=0x%04x sys=0x%04x cf=0x%04x\n",
			 ret, tfa98xx->profile_ctl, tfa98xx->vstep_ctl,
			 status, sysctrl, cfstatus);
	}

	mutex_unlock(&tfa98xx->dsp_init_lock);
}

/*
 * ASOC OPS
*/

static u32 tfa98xx_asrc_rates[] = {
	8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000
};

static struct snd_pcm_hw_constraint_list constraints_12_24 = {
	.list   = tfa98xx_asrc_rates,
	.count  = ARRAY_SIZE(tfa98xx_asrc_rates),
};

static int tfa98xx_set_dai_sysclk(struct snd_soc_dai *codec_dai,
				  int clk_id, unsigned int freq, int dir)
{
	struct tfa98xx *tfa98xx =
				snd_soc_component_get_drvdata(codec_dai->component);

	pr_debug("%s() freq %d, dir %d\n", __func__, freq, dir);

	tfa98xx->sysclk = freq;
	return 0;
}

static int tfa98xx_set_dai_fmt(struct snd_soc_dai *codec_dai, unsigned int fmt)
{
	struct snd_soc_component *component = codec_dai->component;
	int val;
	int ret;

	pr_debug("\n");

	/* set master/slave audio interface */
	switch (fmt & SND_SOC_DAIFMT_MASTER_MASK) {
	case SND_SOC_DAIFMT_CBC_CFC:
		/* default value */
		break;
	case SND_SOC_DAIFMT_CBP_CFP:
	default:
		/* only supports Slave mode */
		pr_err("tfa98xx: invalid DAI master/slave interface\n");
		return -EINVAL;
	}
	val = snd_soc_component_read(component, TFA98XX_AUDIOREG);
	if (val < 0)
		return val;
	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
		/* default value */
		break;
	case SND_SOC_DAIFMT_RIGHT_J:
		val &= ~(TFA98XX_FORMAT_MASK);
		val |= TFA98XX_FORMAT_LSB;
		break;
	case SND_SOC_DAIFMT_LEFT_J:
		val &= ~(TFA98XX_FORMAT_MASK);
		val |= TFA98XX_FORMAT_MSB;
		break;
	default:
		pr_err("tfa98xx: invalid DAI interface format\n");
		return -EINVAL;
	}

	ret = snd_soc_component_write(component, TFA98XX_AUDIOREG, val);
	return ret;
}

static int tfa98xx_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(component);

	pr_debug("Store rate: %d\n", params_rate(params));

	/* Store rate for further use during DSP init */
	tfa98xx->rate = params_rate(params);

	return 0;
}

static int tfa98xx_set_running(struct tfa98xx *tfa98xx, bool running)
{
	int ret = 0;

	/*
	 * Both workers take dsp_init_lock. Drain them before taking that mutex,
	 * otherwise cancellation can wait forever for a worker blocked on it.
	 */
	if (!running) {
		WRITE_ONCE(tfa98xx->monitor_status, 0);
		cancel_delayed_work_sync(&tfa98xx->delay_work);
		cancel_work_sync(&tfa98xx->init_work);
	}

	mutex_lock(&tfa98xx->dsp_init_lock);

	if (!running) {
		tfa98xx->desired_running = false;
		/*
		 * need to wait for amp to stop switching, to minimize
		 * pop, else I2S clk is going away too soon interrupting
		 * the dsp from smothering the amp pop while turning it
		 * off, It shouldn't take more than 50 ms for the amp
		 * switching to stop.
		 */
		ret = tfa98xx_dsp_stop(tfa98xx);
		tfa98xx->dsp_init = TFA98XX_DSP_INIT_PENDING;
	} else if (!defer_dsp_start) {
		tfa98xx->desired_running = true;
		WRITE_ONCE(tfa98xx->monitor_status, 1);
		/*
		 * C2C playback has no PCM trigger callback. Kick its monitor now,
		 * not one second into a short sound. Factory startup itself powers
		 * the chip and waits for AREF/PLL before accessing CoolFlux;
		 * checking those bits here while PWDN is set would deadlock.
		 * mod_delayed_work also advances an already-pending idle monitor.
		 */
		mod_delayed_work(tfa98xx->tfa98xx_wq, &tfa98xx->delay_work, 0);
	}

	mutex_unlock(&tfa98xx->dsp_init_lock);

	return ret;
}

static int tfa98xx_digital_mute(struct snd_soc_dai *dai, int mute)
{
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(dai->component);

	/* Real C2C links invoke mute_stream even in deferred safe-probe mode. */
	if (defer_dsp_start)
		return 0;

	pr_debug("state: %d\n", mute);
	return tfa98xx_set_running(tfa98xx, !mute);
}

static int tfa98xx_mute_stream(struct snd_soc_dai *dai, int mute, int stream)
{
	if (stream != SNDRV_PCM_STREAM_PLAYBACK)
		return 0;

	return tfa98xx_digital_mute(dai, mute);
}

static int tfa98xx_startup(struct snd_pcm_substream *substream,
				   struct snd_soc_dai *dai)
{
	pr_debug("\n");
	if (NULL == substream->runtime) {
		pr_warn("runtime is NULL. I think it is offload now.\n");
		return 0;
	}

	snd_pcm_hw_constraint_list(substream->runtime, 0,
				   SNDRV_PCM_HW_PARAM_RATE,
				   &constraints_12_24);

	return 0;
}

static void tfa98xx_shutdown(struct snd_pcm_substream *substream,
				   struct snd_soc_dai *dai)
{
	pr_debug("\n");
}

/* Trigger callback is atomic function, It gets called when pcm is started */

static int tfa98xx_trigger(struct snd_pcm_substream *substream, int cmd,
			   struct snd_soc_dai *dai)
{
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(dai->component);
	int ret = 0;

	pr_debug("cmd: %d\n", cmd);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		/*
		 * The original Xiaomi driver deferred DSP init until I2S clocks
		 * are running. Keep safe-probe mode passive, but once explicitly
		 * enabled allow normal Linux playback to kick the factory DSP.
		 */
		if (!defer_dsp_start)
			queue_work(tfa98xx->tfa98xx_wq, &tfa98xx->init_work);
		break;
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		break;
	default:
		ret = -EINVAL;
	}

	return ret;
}

/*
 * ASOC controls
 */

/*
 * The MiPad2 amplifier links are no_pcm graph anchors, not the codec-to-codec
 * link that powers RT5659 AIF2. Neither their PCM trigger nor mute_stream is
 * called when that separate link powers up. Follow the actual speaker path.
 *
 * DAPM powers the AIF/DAI and C2C clock path before this mixer, and powers this
 * mixer down before them. Drain DSP work and stop the amp while BCLK is still
 * available. Do not add a supply event: supplies power up before the clock DAI.
 */
static int tfa98xx_output_event(struct snd_soc_dapm_widget *w,
			      struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(component);

	/* Safe-probe mode must not start DSP work or write stop registers. */
	if (defer_dsp_start)
		return 0;

	switch (event) {
	case SND_SOC_DAPM_POST_PMU:
		return tfa98xx_set_running(tfa98xx, true);
	case SND_SOC_DAPM_PRE_PMD:
		return tfa98xx_set_running(tfa98xx, false);
	default:
		return -EINVAL;
	}
}

/* The machine supplies Left/Right name_prefix; keep codec names local. */
static const struct snd_soc_dapm_widget tfa98xx_dapm_widgets[] = {
	SND_SOC_DAPM_MIXER_E("NXP Output Mixer", SND_SOC_NOPM, 0, 0, NULL, 0,
			     tfa98xx_output_event,
			     SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("OUT"),
};


/*
 * Helpers for profile selection controls
 */
static int tfa98xx_apply_live_control(struct tfa98xx *tfa98xx, int profile,
				     int vstep)
{
	int ret;

	lockdep_assert_held(&tfa98xx->dsp_init_lock);
	if (READ_ONCE(defer_dsp_start) || !tfa98xx->desired_running ||
	    !READ_ONCE(tfa98xx->monitor_status) ||
	    tfa98xx->dsp_init != TFA98XX_DSP_INIT_DONE)
		return 0;

	ret = tfa98xx_is_amp_running(tfa98xx);
	if (ret <= 0)
		return ret;

	ret = tfa98xx_dsp_start(tfa98xx, profile, vstep);
	if (ret == -ENODATA)
		tfa98xx->dsp_init = TFA98XX_DSP_INIT_NO_CALIBRATION;
	else if (ret)
		tfa98xx->dsp_init = TFA98XX_DSP_INIT_FAIL;
	return ret;
}

static int tfa98xx_get_profile_ctl(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(component);

	guard(mutex)(&tfa98xx->dsp_init_lock);
	ucontrol->value.enumerated.item[0] = tfa98xx->profile_ctl;

	return 0;
}

static int tfa98xx_set_profile_ctl(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(component);
	struct tfaprofile *profiles =
				(struct tfaprofile *)kcontrol->private_value;
	struct tfaprofile *prof_old;
	struct tfaprofile *prof_new;
	unsigned int profile = ucontrol->value.enumerated.item[0];
	int selected, vstep, ret;

	guard(mutex)(&tfa98xx->dsp_init_lock);
	selected = tfa98xx->profile_ctl;
	if (!profiles || tfa98xx->profile_count <= 0 ||
	    selected < 0 || selected >= tfa98xx->profile_count ||
	    profile >= (unsigned int)tfa98xx->profile_count) {
		pr_err("No profiles\n");
		return -EINVAL;
	}

	if ((unsigned int)selected == profile)
		return 0;

	/* Mixer changes may be staged while the hardware is powered down. */
	prof_old = &profiles[selected];
	prof_new = &profiles[profile];
	if (!prof_old->vsteps || !prof_new->vsteps)
		return -EINVAL;

	vstep = tfa98xx->vstep_ctl * prof_new->vsteps / prof_old->vsteps;
	if (vstep >= prof_new->vsteps)
		vstep = prof_new->vsteps - 1;

	pr_debug("active profile %d, new profile %d\n",
		 tfa98xx->profile_current, (int)profile);

	ret = tfa98xx_apply_live_control(tfa98xx, profile, vstep);
	if (ret)
		return ret;

	prof_new->vstep = vstep;
	prof_old->vstep = tfa98xx->vstep_ctl;
	tfa98xx->profile_ctl = profile;
	tfa98xx->vstep_ctl = vstep;

	return 1;
}

static int tfa98xx_info_profile_ctl(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_info *uinfo)
{
	struct tfaprofile *profiles =
				(struct tfaprofile *)kcontrol->private_value;
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(component);

	if (!profiles || tfa98xx->profile_count <= 0) {
		pr_err("No profiles\n");
		return  -EINVAL;
	}

	uinfo->type = SNDRV_CTL_ELEM_TYPE_ENUMERATED;
	uinfo->count = 1;
	uinfo->value.enumerated.items = tfa98xx->profile_count;

	if (uinfo->value.enumerated.item >= uinfo->value.enumerated.items)
		uinfo->value.enumerated.item = uinfo->value.enumerated.items - 1;

	strscpy(uinfo->value.enumerated.name,
		profiles[uinfo->value.enumerated.item].name,
		sizeof(uinfo->value.enumerated.name));

	return 0;
}

/*
 * Helpers for volume through vstep controls
 */
static int tfa98xx_get_vol_ctl(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct tfaprofile *profiles =
				(struct tfaprofile *)kcontrol->private_value;
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(component);
	int index;
	struct tfaprofile *prof;

	guard(mutex)(&tfa98xx->dsp_init_lock);
	index = tfa98xx->profile_ctl;
	if (!profiles || index < 0 || index >= tfa98xx->profile_count)
		return -EINVAL;
	prof = &profiles[index];
	if (!prof->vsteps)
		return -EINVAL;

	ucontrol->value.integer.value[0] = prof->vsteps - prof->vstep - 1;

	pr_debug("%s: %d/%d\n", prof->name, prof->vstep, prof->vsteps - 1);

	return 0;
}

static int tfa98xx_set_vol_ctl(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct tfaprofile *profiles =
				(struct tfaprofile *)kcontrol->private_value;
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(component);
	int index;
	struct tfaprofile *prof;
	long requested = ucontrol->value.integer.value[0];
	int vstep;
	int ret;

	guard(mutex)(&tfa98xx->dsp_init_lock);
	index = tfa98xx->profile_ctl;
	if (!profiles || index < 0 || index >= tfa98xx->profile_count)
		return -EINVAL;
	prof = &profiles[index];
	if (!prof->vsteps || requested < 0 || requested >= prof->vsteps)
		return -EINVAL;
	vstep = prof->vsteps - requested - 1;

	if (prof->vstep == vstep)
		return 0;

	ret = tfa98xx_apply_live_control(tfa98xx, index, vstep);
	if (ret)
		return ret;

	prof->vstep = vstep;
	tfa98xx->vstep_ctl = vstep;

	return 1;
}

static int tfa98xx_info_vol_ctl(struct snd_kcontrol *kcontrol,
		       struct snd_ctl_elem_info *uinfo)
{
	struct tfaprofile *profiles =
				(struct tfaprofile *)kcontrol->private_value;
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(component);
	int index;
	struct tfaprofile *prof;

	guard(mutex)(&tfa98xx->dsp_init_lock);
	index = tfa98xx->profile_ctl;
	if (!profiles || index < 0 || index >= tfa98xx->profile_count)
		return -EINVAL;
	prof = &profiles[index];
	if (!prof->vsteps)
		return -EINVAL;

	pr_debug("%s [0..%d]\n", prof->name, prof->vsteps - 1);

	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = prof->vsteps - 1;

	return 0;
}

static int tfa98xx_get_stop_ctl(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(component);

	ucontrol->value.integer.value[0] =
		tfa98xx_is_pwdn(tfa98xx) ? 1 : 0;
	return 0;
}

static int tfa98xx_set_stop_ctl(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(component);
	long requested = ucontrol->value.integer.value[0];
	int ret;

	if (requested < 0 || requested > 1)
		return -EINVAL;

	/* ALSA state restore may write this control during a deferred boot. */
	if (READ_ONCE(defer_dsp_start))
		return 0;

	/* Controls must obey the same worker draining/locking as C2C mute. */
	ret = tfa98xx_set_running(tfa98xx, !requested);
	return ret ? ret : 1;
}

/* Per-component name_prefix distinguishes the two instances. */
static const struct snd_kcontrol_new tfa98xx_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Profile",
		.info = tfa98xx_info_profile_ctl,
		.get = tfa98xx_get_profile_ctl,
		.put = tfa98xx_set_profile_ctl,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Master Volume",
		.info = tfa98xx_info_vol_ctl,
		.get = tfa98xx_get_vol_ctl,
		.put = tfa98xx_set_vol_ctl,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Stop",
		.info = snd_soc_info_bool_ext,
		.get = tfa98xx_get_stop_ctl,
		.put = tfa98xx_set_stop_ctl,
	}
};


static const struct snd_soc_dai_ops tfa98xx_ops = {
	.hw_params	= tfa98xx_hw_params,
	.set_fmt	= tfa98xx_set_dai_fmt,
	.set_sysclk	= tfa98xx_set_dai_sysclk,
	.startup	= tfa98xx_startup,
	.shutdown	= tfa98xx_shutdown,
	.trigger	= tfa98xx_trigger,
	.mute_stream	= tfa98xx_mute_stream,
};


static struct snd_soc_dai_driver tfa98xx_dai = {
	.name = "tfa989x-hifi",
	.playback = {
		.stream_name = NULL,
		.channels_min = 1,
		.channels_max = 2,
		.rates = TFA98XX_RATES,
		.formats = TFA98XX_FORMATS,},
	.ops = &tfa98xx_ops,
	.symmetric_rate = 1,
};

static int tfa98xx_probe(struct snd_soc_component *component)
{
	struct tfa98xx *tfa98xx = snd_soc_component_get_drvdata(component);
	struct snd_soc_dapm_route dapm_routes[2] = { };
	struct snd_kcontrol_new *controls;
	int ret;
	u16 rev;

	tfa98xx->component = component;
	/* A previous driver may have bypassed CF without setting the ACS latch. */
	tfa98xx->needs_full_init = true;

	/*
	 * some device require a dummy read in order to generate
	 * i2c clocks when accessing the device for the first time
	 */
	snd_soc_component_read(component, TFA98XX_REVISIONNUMBER);

	rev = snd_soc_component_read(component, TFA98XX_REVISIONNUMBER);
	dev_dbg(component->dev, "ID revision 0x%04x\n", rev);
	tfa98xx->rev = rev & 0xff;
	tfa98xx->subrev = (rev >> 8) & 0xff;

	ret = tfa98xx_cnt_loadfile(tfa98xx, 0);
	if (ret != 0)
		return ret;

	dev_info(component->dev,
		 "factory container ready: %s profiles=%d defer_dsp_start=%d\n",
		 tfa98xx->fw.name, tfa98xx->profile_count, defer_dsp_start);

	/* Only these two factory container devices are supported. */
	if (tfa98xx->i2c->addr != 0x34 && tfa98xx->i2c->addr != 0x37) {
		dev_err(component->dev, "unsupported TFA9890 address 0x%02x\n",
			tfa98xx->i2c->addr);
		return -EINVAL;
	}

	ret = snd_soc_dapm_new_controls(snd_soc_component_to_dapm(component),
				      tfa98xx_dapm_widgets,
				      ARRAY_SIZE(tfa98xx_dapm_widgets));
	if (ret)
		return ret;

	dapm_routes[0].sink = "NXP Output Mixer";
	dapm_routes[0].control = NULL;
	dapm_routes[0].source = tfa98xx->playback_stream_name;
	dapm_routes[1].sink = "OUT";
	dapm_routes[1].control = NULL;
	dapm_routes[1].source = "NXP Output Mixer";
	ret = snd_soc_dapm_add_routes(snd_soc_component_to_dapm(component),
				      dapm_routes, ARRAY_SIZE(dapm_routes));
	if (ret)
		return ret;

	tfa98xx->profile_current = 0;
	tfa98xx->vstep_current = 0;
	tfa98xx->profile_ctl = 0;
	tfa98xx->vstep_ctl = 0;

	/* Never publish one amplifier's profile pointer through a shared template. */
	controls = devm_kmemdup(component->dev, tfa98xx_controls,
			       sizeof(tfa98xx_controls), GFP_KERNEL);
	if (!controls)
		return -ENOMEM;
	controls[0].private_value = (unsigned long)tfa98xx->profiles;
	controls[1].private_value = (unsigned long)tfa98xx->profiles;

	ret = snd_soc_add_component_controls(component, controls,
					     ARRAY_SIZE(tfa98xx_controls));
	if (ret)
		return ret;

	/*
	 * A deferred factory boot can check both speakers without starting
	 * CoolFlux, programming MTP or exposing raw register access.
	 * Failure is diagnostic: the existing gate still applies at start.
	 */
	if (READ_ONCE(defer_dsp_start)) {
		mutex_lock(&tfa98xx->dsp_init_lock);
		ret = tfa98xx_dsp_calibration_status(tfa98xx);
		mutex_unlock(&tfa98xx->dsp_init_lock);
		dev_info(component->dev, "deferred speaker calibration status: %d\n", ret);
	}

	dev_dbg(component->dev, "tfa98xx component(%s) registered",
		dev_name(&tfa98xx->i2c->dev));

	return 0;
}

static void tfa98xx_remove(struct snd_soc_component *component)
{
	dev_info(component->dev, "tfa98xx component removed");
}

static const struct snd_soc_component_driver tfa98xx_soc_component = {
	.probe = tfa98xx_probe,
	.remove = tfa98xx_remove,
};

#ifdef CONFIG_SND_SOC_TFA98XX_DEBUG
static ssize_t tfa98xx_reg_write(struct file *filp, struct kobject *kobj,
				struct bin_attribute *bin_attr,
				char *buf, loff_t off, size_t count)
{
	struct device *dev = container_of(kobj, struct device, kobj);
	struct tfa98xx *tfa98xx = dev_get_drvdata(dev);

	pr_debug("count = %d\n", count);

	if (count != 1) {
		pr_debug("invalid register address");
		return -EINVAL;
	}

	tfa98xx->reg = buf[0];

	return 1;
}

static ssize_t tfa98xx_rw_write(struct file *filp, struct kobject *kobj,
				struct bin_attribute *bin_attr,
				char *buf, loff_t off, size_t count)
{
	struct device *dev = container_of(kobj, struct device, kobj);
	struct tfa98xx *tfa98xx = dev_get_drvdata(dev);
	u8 *data;
	int ret;

	pr_debug("count = %d\n", count);

	data = kmalloc(count+1, GFP_KERNEL);
	if (data == NULL) {
		pr_debug("can not allocate memory\n");
		return  -ENOMEM;
	}

	data[0] = tfa98xx->reg;
	memcpy(&data[1], buf, count);
	ret = i2c_master_send(tfa98xx->i2c, data, count+1);

	kfree(data);

	return ret;
}

static ssize_t tfa98xx_rw_read(struct file *filp, struct kobject *kobj,
				struct bin_attribute *bin_attr,
				char *buf, loff_t off, size_t count)
{
	struct device *dev = container_of(kobj, struct device, kobj);
	struct tfa98xx *tfa98xx = dev_get_drvdata(dev);
	struct i2c_msg msgs[] = {
		{
			.addr = tfa98xx->i2c->addr,
			.flags = 0,
			.len = 1,
			.buf = &tfa98xx->reg,
		},
		{
			.addr = tfa98xx->i2c->addr,
			.flags = I2C_M_RD,
			.len = count,
			.buf = buf,
		},
	};
	int ret;

	pr_debug("count = %d\n", count);

	ret = i2c_transfer(tfa98xx->i2c->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;

	/* ret contains the number of i2c messages send */
	return 1 + ((ret > 1) ? count : 0);
}

static ssize_t tfa98xx_dspmsg_write(struct file *filp, struct kobject *kobj,
				struct bin_attribute *bin_attr,
				char *buf, loff_t off, size_t count)
{
	struct device *dev = container_of(kobj, struct device, kobj);
	struct tfa98xx *tfa98xx = dev_get_drvdata(dev);
	int ret = 0;

	pr_debug("count = %d\n", count);

	ret = tfa98xx_dsp_msg_write(tfa98xx, count, buf);
	if (ret)
		return ret;

	return count;
}

static ssize_t tfa98xx_dspmsg_read(struct file *filp, struct kobject *kobj,
				struct bin_attribute *bin_attr,
				char *buf, loff_t off, size_t count)
{
	struct device *dev = container_of(kobj, struct device, kobj);
	struct tfa98xx *tfa98xx = dev_get_drvdata(dev);
	int ret = 0;

	pr_debug("count = %d\n", count);

	ret = tfa98xx_dsp_msg_read(tfa98xx, count, buf);
	if (ret)
		return ret;

	return count;
}

static ssize_t tfa98xx_dspmsg_retries_set(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t size)
{
	struct tfa98xx *tfa98xx = dev_get_drvdata(dev);
	int val, tmp, status = 0;

	status = sscanf(buf, "%d%n", &val, &tmp);
	if (status < 0 || status == 0) {
		pr_debug("Error setting dsp_msg_retries\n");
		return -EINVAL;
	}
	tfa98xx->dsp_msg_retries = val;

	pr_debug("dsp_msg_retries = %d\n", tfa98xx->dsp_msg_retries);

	return size;
}

static ssize_t tfa98xx_dspmsg_retries_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct tfa98xx *tfa98xx = dev_get_drvdata(dev);
	ssize_t status = 0;

	status += sprintf(&buf[status], "%d\n", tfa98xx->dsp_msg_retries);

	return status;
}


static struct bin_attribute dev_attr_rw = {
	.attr = {
		.name = "rw",
		.mode = S_IRUSR | S_IWUSR,
	},
	.size = 0,
	.read = tfa98xx_rw_read,
	.write = tfa98xx_rw_write,
};

static struct bin_attribute dev_attr_reg = {
	.attr = {
		.name = "reg",
		.mode = S_IWUSR,
	},
	.size = 0,
	.read = NULL,
	.write = tfa98xx_reg_write,
};

static struct bin_attribute dev_attr_dspmsg = {
	.attr = {
		.name = "dspmsg",
		.mode = S_IRUSR | S_IWUSR,
	},
	.size = 0,
	.read = tfa98xx_dspmsg_read,
	.write = tfa98xx_dspmsg_write,
};

static DEVICE_ATTR(dspmsg_retries, S_IRUSR | S_IWUSR,
		tfa98xx_dspmsg_retries_show, tfa98xx_dspmsg_retries_set);
#endif

static ssize_t tfa98xx_monitor_status_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t size)
{
	struct tfa98xx *tfa98xx = dev_get_drvdata(dev);
	int val, tmp, status = 0;

	status = sscanf(buf, "%d%n", &val, &tmp);
	if (status < 0 || status == 0) {
		pr_debug("Error setting monitor status.\n");
		return -EINVAL;
	}
	if (val) {
		WRITE_ONCE(tfa98xx->monitor_status, 1);
	} else {
		WRITE_ONCE(tfa98xx->monitor_status, 0);
	}

	pr_debug("monitor_status = %d\n",
		 READ_ONCE(tfa98xx->monitor_status));

	return size;
}

static ssize_t tfa98xx_monitor_status_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct tfa98xx *tfa98xx = dev_get_drvdata(dev);
	ssize_t status = 0;

	status += sprintf(&buf[status], "%d\n",
			  READ_ONCE(tfa98xx->monitor_status));

	return status;
}

static DEVICE_ATTR(monitor, S_IRUSR|S_IWUSR|S_IRGRP|S_IROTH,
		tfa98xx_monitor_status_show, tfa98xx_monitor_status_store);

static const struct regmap_config tfa98xx_regmap = {
	.reg_bits = 8,
	.val_bits = 16,
	.max_register = TFA98XX_MAX_REGISTER,
	.writeable_reg = tfa98xx_writeable_reg,
	.cache_type = REGCACHE_NONE,
};

static int tfa98xx_i2c_probe(struct i2c_client *i2c)
{
	struct tfa98xx *tfa98xx;
	int ret;
	struct snd_soc_dai_driver *dai_drv;

	if (!i2c_check_functionality(i2c->adapter, I2C_FUNC_I2C)) {
		dev_err(&i2c->dev, "check_functionality failed\n");
		return -EIO;
	}

	tfa98xx = devm_kzalloc(&i2c->dev, sizeof(struct tfa98xx),
			       GFP_KERNEL);
	if (tfa98xx == NULL)
		return -ENOMEM;

	tfa98xx->i2c = i2c;
	tfa98xx->dsp_init = TFA98XX_DSP_INIT_PENDING;

	tfa98xx->regmap = devm_regmap_init_i2c(i2c, &tfa98xx_regmap);
	if (IS_ERR(tfa98xx->regmap)) {
		ret = PTR_ERR(tfa98xx->regmap);
		dev_err(&i2c->dev, "Failed to allocate regmap: %d\n", ret);
		return ret;
	}

	i2c_set_clientdata(i2c, tfa98xx);
	mutex_init(&tfa98xx->dsp_init_lock);

	/* work queue will be used to load DSP fw on first audio playback */
	tfa98xx->tfa98xx_wq = create_singlethread_workqueue("tfa98xx");
	if (tfa98xx->tfa98xx_wq == NULL) {
		ret = -ENOMEM;
		goto wq_fail;
	}

	INIT_WORK(&tfa98xx->init_work, tfa98xx_dsp_init);
	INIT_DELAYED_WORK(&tfa98xx->delay_work, tfa98xx_monitor);

#ifdef CONFIG_SND_SOC_TFA98XX_DEBUG
	/* Register the sysfs files for debugging */
	ret = device_create_bin_file(&i2c->dev, &dev_attr_rw);
	if (ret)
		dev_info(&i2c->dev, "error creating sysfs files\n");
	ret = device_create_bin_file(&i2c->dev, &dev_attr_reg);
	if (ret)
		dev_info(&i2c->dev, "error creating sysfs files\n");
	ret = device_create_bin_file(&i2c->dev, &dev_attr_dspmsg);
	if (ret)
		dev_info(&i2c->dev, "error creating sysfs files\n");

	tfa98xx->dsp_msg_retries = 50;
	ret = device_create_file(&i2c->dev, &dev_attr_dspmsg_retries);
	if (ret)
		dev_info(&i2c->dev, "error creating sysfs files\n");


#endif
	WRITE_ONCE(tfa98xx->monitor_status, defer_dsp_start ? 0 : 1);

	/* register component */
	dai_drv = devm_kzalloc(&i2c->dev, sizeof(struct snd_soc_dai_driver),
				GFP_KERNEL);
	if (dai_drv == NULL) {
		ret = -ENOMEM;
		goto codec_fail;
	}

	*dai_drv = tfa98xx_dai;
	/* Resolves to Left/Right HiFi Playback through codec_conf prefixes. */
	strscpy(tfa98xx->playback_stream_name, "HiFi Playback",
		sizeof(tfa98xx->playback_stream_name));
	dai_drv->playback.stream_name = tfa98xx->playback_stream_name;

	ret = devm_snd_soc_register_component(&i2c->dev, &tfa98xx_soc_component,
			dai_drv, 1);
	if (ret < 0) {
		pr_err("%s: Error registering tfa98xx component", __func__);
		goto codec_fail;
	}

	ret = device_create_file(&i2c->dev, &dev_attr_monitor);
	if (ret)
		dev_info(&i2c->dev, "error creating monitor sysfs files\n");

	pr_debug("tfa98xx probed successfully!");

	return 0;

codec_fail:
	destroy_workqueue(tfa98xx->tfa98xx_wq);
wq_fail:
	
	return ret;
}

static void tfa98xx_i2c_remove(struct i2c_client *client)
{
	struct tfa98xx *tfa98xx = i2c_get_clientdata(client);

	device_remove_file(&client->dev, &dev_attr_monitor);

#ifdef CONFIG_SND_SOC_TFA98XX_DEBUG
	device_remove_bin_file(&client->dev, &dev_attr_dspmsg);
	device_remove_bin_file(&client->dev, &dev_attr_reg);
	device_remove_bin_file(&client->dev, &dev_attr_rw);
	device_remove_file(&client->dev, &dev_attr_dspmsg_retries);
#endif
	/* Stop the self-rearming monitor before draining its workqueue. */
	WRITE_ONCE(tfa98xx->monitor_status, 0);
	cancel_delayed_work_sync(&tfa98xx->delay_work);
	cancel_work_sync(&tfa98xx->init_work);
	destroy_workqueue(tfa98xx->tfa98xx_wq);
}

static const struct i2c_device_id tfa98xx_i2c_id[] = {
	{ "tfa98xx", 0 },
	{ "tfa9890", 0 },
#ifdef CONFIG_ACPI
	{ "i2c-NXP9890:00", 0},
	{ "i2c-NXP9890:01", 0},
#endif
	{ }
};
MODULE_DEVICE_TABLE(i2c, tfa98xx_i2c_id);

#ifdef CONFIG_OF
static struct of_device_id tfa98xx_match_tbl[] = {
	{ .compatible = "nxp,tfa98xx" },
	{ },
};
MODULE_DEVICE_TABLE(of, tfa98xx_match_tbl);
#endif

#ifdef CONFIG_ACPI
static struct acpi_device_id tfa98xx_acpi_match[] = {
	{ "TFA98xx", 0 },
	{ "NXP9890", 0 },
	{ },
};
MODULE_DEVICE_TABLE(acpi, tfa98xx_acpi_match);
#endif

static struct i2c_driver tfa98xx_i2c_driver = {
	.driver = {
		.name = "tfa98xx",
		.owner = THIS_MODULE,
#ifdef CONFIG_OF
		.of_match_table = of_match_ptr(tfa98xx_match_tbl),
#endif
#ifdef CONFIG_ACPI
		.acpi_match_table = ACPI_PTR(tfa98xx_acpi_match),
#endif
	},
	.probe =    tfa98xx_i2c_probe,
	.remove =   tfa98xx_i2c_remove,
	.id_table = tfa98xx_i2c_id,
};

module_i2c_driver(tfa98xx_i2c_driver);

MODULE_DESCRIPTION("ASoC tfa98xx component driver");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("NXP");

MODULE_FIRMWARE("tfa98xx.cnt");
