// SPDX-License-Identifier: GPL-2.0-only
/*
 *  cht_bsw_rt5659.c - ASoc Machine driver for Intel Cherryview-based platforms
 *                     Cherrytrail and Braswell, with RT5659 codec.
 *
 *  Copyright (C) 2014 Intel Corp
 *  Author: Subhransu S. Prusty <subhransu.s.prusty@intel.com>
 *          Mengdong Lin <mengdong.lin@intel.com>
 */

#include <linux/dmi.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/platform_data/x86/cht-rt5659.h>
#include <linux/platform_device.h>
#include <linux/clk.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/jack.h>
#include <sound/soc-acpi.h>
#include "../../codecs/rt5659.h"
#include "../atom/sst-atom-controls.h"
#include "../common/soc-intel-quirks.h"


/* The platform clock #3 outputs 19.2Mhz clock to codec as I2S MCLK */
#define CHT_PLAT_CLK_3_HZ	19200000
#define CHT_CODEC_DAI	"rt5659-aif1"
#define CHT_CODEC_DAI2	"rt5659-aif2"
#define CHT_CODEC_DAI3	"rt5659-aif3"

struct cht_mc_private {
	struct snd_soc_jack headset;
	struct notifier_block jack_nb;
	char codec_name[SND_ACPI_I2C_ID_LEN];
	struct clk *mclk;
	bool use_ssp0;
	struct snd_soc_dai_link_component ssp_cpu, ssp_codec;
	struct snd_soc_dai_link_component speaker_cpu, dsp_platform;
};

/* Headset jack detection DAPM pins */
static struct snd_soc_jack_pin cht_bsw_headset_pins[] = {
	{
		.pin = "Headset Mic",
		.mask = SND_JACK_MICROPHONE,
	},
	{
		.pin = "Headphone",
		.mask = SND_JACK_HEADPHONE,
	},
};

static int platform_clock_control(struct snd_soc_dapm_widget *w,
		struct snd_kcontrol *k, int  event)
{
	struct snd_soc_dapm_context *dapm = w->dapm;
	struct snd_soc_card *card = snd_soc_dapm_to_card(dapm);
	struct snd_soc_dai *codec_dai;
	struct cht_mc_private *ctx = snd_soc_card_get_drvdata(card);
	int ret;

	codec_dai = snd_soc_card_get_codec_dai(card, CHT_CODEC_DAI);
	if (!codec_dai) {
		dev_err(card->dev, "Codec dai not found; Unable to set platform clock\n");
		return -EIO;
	}

	if (SND_SOC_DAPM_EVENT_ON(event)) {
		if (ctx->mclk) {
			ret = clk_prepare_enable(ctx->mclk);
			if (ret < 0) {
				dev_err(card->dev,
					"could not configure MCLK state");
				return ret;
			}
		}

		/* set codec PLL source to the 19.2MHz platform clock (MCLK) */
		ret = snd_soc_dai_set_pll(codec_dai, 0, RT5659_PLL1_S_MCLK,
				CHT_PLAT_CLK_3_HZ, 48000 * 512);
		if (ret < 0) {
			dev_err(card->dev, "can't set codec pll: %d\n", ret);
			return ret;
		}

		/* set codec sysclk source to PLL */
		ret = snd_soc_dai_set_sysclk(codec_dai, RT5659_SCLK_S_PLL1,
			48000 * 512, SND_SOC_CLOCK_IN);
		if (ret < 0) {
			dev_err(card->dev, "can't set codec sysclk: %d\n", ret);
			return ret;
		}
	} else {
		/* Set codec sysclk source to its internal clock because codec
		 * PLL will be off when idle and MCLK will also be off by ACPI
		 * when codec is runtime suspended. Codec needs clock for jack
		 * detection and button press.
		 */
		ret = snd_soc_dai_set_sysclk(codec_dai, RT5659_SCLK_S_RCCLK,
						 48000 * 512, SND_SOC_CLOCK_IN);
		if (ret < 0) {
			dev_err(card->dev, "failed to set codec sysclk: %d\n", ret);
			return ret;
		}

		if (ctx->mclk)
			clk_disable_unprepare(ctx->mclk);
	}
	return 0;
}

/*
 * 耳机插入时让扬声器静音。
 *
 * 板上扬声器由两颗 TFA9890 驱动，音频由 rt5659 的 AIF2 引脚送出。功放自身的
 * 通断由它的 DAPM 链（OUT -> AMPE -> POWER）管理；直接写 SYS_CTRL 会和 DAPM
 * 抢同一批寄存器位，播放时被覆盖，所以这里改成切断 OUT widget 的连通性，
 * 让 DAPM 自己把功放断电 / 恢复。
 *
 * widget 名带 codec_conf 里配置的 name_prefix（Left/Right）。
 */
static int cht_spk_power_apply(struct snd_soc_card *card, bool on)
{
	struct snd_soc_component *component;

	for_each_card_components(card, component) {
		int ret;

		if (strncmp(component->name, "i2c-tfa9890", 11))
			continue;

		/*
		 * 传【不带前缀】的 widget 名：dapm_find_widget() 会用
		 * component->name_prefix 自己拼成 "Left OUT" 再去查表。
		 * 这里若自己加前缀，会被加成 "Left Left OUT" 而查不到。
		 */
		if (on)
			ret = snd_soc_dapm_enable_pin(snd_soc_component_to_dapm(component), "OUT");
		else
			ret = snd_soc_dapm_disable_pin(snd_soc_component_to_dapm(component), "OUT");
		if (ret < 0) {
			dev_err(card->dev, "failed to %s OUT on %s: %d\n",
				on ? "enable" : "disable", component->name, ret);
			continue;
		}

		snd_soc_dapm_sync(snd_soc_component_to_dapm(component));

		dev_info(card->dev, "TFA9890 %s: output %s\n", component->name,
			 on ? "enabled" : "disabled");
	}

	return 0;
}

static int cht_jack_notify(struct notifier_block *nb, unsigned long status,
			   void *data)
{
	struct snd_soc_jack *jack = data;
	struct snd_soc_card *card = jack->card;
	bool hp = status & SND_JACK_HEADPHONE;

	/* 插着耳机就把扬声器功放断电，拔出再恢复 */
	cht_spk_power_apply(card, !hp);

	return NOTIFY_OK;
}

static const struct snd_soc_dapm_widget cht_dapm_widgets[] = {
	SND_SOC_DAPM_HP("Headphone", NULL),
	SND_SOC_DAPM_MIC("Headset Mic", NULL),
	SND_SOC_DAPM_MIC("Int Mic", NULL),
	SND_SOC_DAPM_SPK("Ext Spk", NULL),
	SND_SOC_DAPM_SUPPLY("Platform Clock", SND_SOC_NOPM, 0, 0,
			platform_clock_control, SND_SOC_DAPM_PRE_PMU |
			SND_SOC_DAPM_POST_PMD),
};

static const struct snd_soc_dapm_route cht_audio_map[] = {
	{"IN1P", NULL, "Headset Mic"},
	{"IN1N", NULL, "Headset Mic"},
	{"IN3P", NULL, "Int Mic"},
	{"IN3N", NULL, "Int Mic"},
	{"IN4P", NULL, "Int Mic"},
	{"IN4N", NULL, "Int Mic"},
	{"Int Mic", NULL, "MICBIAS2"},
	{"Int Mic", NULL, "MICBIAS3"},
	{"Headphone", NULL, "HPOL"},
	{"Headphone", NULL, "HPOR"},
	{"Ext Spk", NULL, "Left OUT"},
	{"Ext Spk", NULL, "Right OUT"},
	/*
	 * The AIF2 transmitter is linked to both amplifier receivers by the
	 * physical codec-to-codec DAI link below.  Do not connect the amps to
	 * AIF2 Playback (the codec's serial receiver) with manual DAPM routes.
	 */
	/*
	 * Platform Clock 是 DAPM supply，负责开关编解码器 MCLK（pmc_plt_clk_3）。
	 * 它必须挂在真实存在的 widget 上：原来挂到 "AIF1 Playback"/"AIF1 Capture"，
	 * 但 SST 平台的 DAI widget 名取自 stream_name（FE 是 "Headset Playback"），
	 * 这两个 widget 并不存在，snd_soc_dapm_add_route() 返回 -ENODEV，
	 * 该 supply 就永远不会上电。这里与 rt5672 / bytcr_rt5640 保持一致，挂在引脚上。
	 */
	{"Headphone", NULL, "Platform Clock"},
	{"Headset Mic", NULL, "Platform Clock"},
	{"Int Mic", NULL, "Platform Clock"},
	{"Ext Spk", NULL, "Platform Clock"},
	/*
	 * Every active board path uses PLL1.  Do not make this dependency
	 * conditional on GLB_CLK: it still selects RC during the resume
	 * power walk, before platform_clock_control(PRE_PMU) selects PLL1.
	 * The codec's conditional I2S routes alone would leave PLL off.
	 * Tie PLL to the board clock supply, not a forced-on pin, so both
	 * supplies can power down when the audio endpoints are inactive.
	 */
	{"Platform Clock", NULL, "PLL"},
};

static const struct snd_soc_dapm_route cht_audio_ssp0_map[] = {
	{"ssp0 Tx", NULL, "modem_out"},
	{"modem_in", NULL, "ssp0 Rx"},
};

/*
 * FE↔BE 的桥接路由。老内核里 FE DAI 的 stream_name 叫 AIF1 Playback/Capture，
 * 主线 SST 平台改名后这两个 widget 已不存在，对应路由加不上（-ENODEV）。
 * FE→BE 的实际通路由平台 DAPM 图提供：
 *   Headset Playback → media1_in → media0_out → pcm0_in → codec_out0 → ssp2 Tx
 *   ssp2 Rx → codec_in0 → pcm1_out → Headset Capture
 * 这里只补板级侧的 codec_inx ↔ ssp2 连线。
 */
static const struct snd_soc_dapm_route cht_audio_ssp2_map[] = {
	{"ssp2 Tx", NULL, "codec_out0"},
	{"ssp2 Tx", NULL, "codec_out1"},
	{"codec_in0", NULL, "ssp2 Rx"},
	{"codec_in1", NULL, "ssp2 Rx"},
};

static const struct snd_kcontrol_new cht_mc_controls[] = {
	SOC_DAPM_PIN_SWITCH("Headphone"),
	SOC_DAPM_PIN_SWITCH("Headset Mic"),
	SOC_DAPM_PIN_SWITCH("Int Mic"),
	SOC_DAPM_PIN_SWITCH("Ext Spk"),
};

static int cht_aif1_hw_params(struct snd_pcm_substream *substream,
					struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);
	unsigned int fmt;
	int ret;
//////////////////////////////////////////////////////////////////
	pr_debug("Enter:%s, codec_dai name: %s\n", __func__,codec_dai->name);

	/* proceed only if dai is valid */
	if (strncmp(codec_dai->name, "rt5659-aif1", 11))
		return 0;

	/* TDM 4 slot 24 bit set the Rx and Tx bitmask to
	 * 4 active slots as 0xF
	 */
	ret = snd_soc_dai_set_tdm_slot(codec_dai, 0xF, 0xF, 4, 24);
	if (ret < 0) {
		pr_err("can't set codec TDM slot %d\n", ret);
		return ret;
	}

	/* TDM slave Mode */
	fmt =   SND_SOC_DAIFMT_DSP_B | SND_SOC_DAIFMT_IB_NF
		| SND_SOC_DAIFMT_CBC_CFC;

	/* Set codec DAI configuration */
	ret = snd_soc_dai_set_fmt(codec_dai, fmt);
	if (ret < 0) {
		pr_err("can't set codec DAI configuration %d\n", ret);
		return ret;
	}
////////////////////////////////////////////////////////////////////

	/* set codec PLL source to the 19.2MHz platform clock (MCLK) */
	ret = snd_soc_dai_set_pll(codec_dai, 0, RT5659_PLL1_S_MCLK,
				  CHT_PLAT_CLK_3_HZ, params_rate(params) * 512);
	if (ret < 0) {
		dev_err(rtd->dev, "can't set codec pll: %d\n", ret);
		return ret;
	}

	/* set codec sysclk source to PLL */
	ret = snd_soc_dai_set_sysclk(codec_dai, RT5659_SCLK_S_PLL1,
					 params_rate(params) * 512,
					 SND_SOC_CLOCK_IN);
	if (ret < 0) {
		dev_err(rtd->dev, "can't set codec sysclk: %d\n", ret);
		return ret;
	}
	return 0;
}

static const struct acpi_gpio_params headset_gpios = { 0, 0, false };

static const struct acpi_gpio_mapping cht_rt5659_gpios[] = {
	{ "headset-gpios", &headset_gpios, 1 },
	{},
};
/*
 * 以下为官方（Android）版基于 snd_soc_jack_gpio + delayed work 的插孔检测参考实现，
 * 依赖 wake_lock、ctx->jack/intr_debounce 等 Android 专有设施，主线无法编译，
 * 仅作参考保留。主线走 IRQ + snd_soc_card_jack_new_pins 的实现，见下方 cht_codec_init。
 */
/*
	hs_gpio.gpio = codec_gpio;

	ctx->intr_debounce = CHT_INTR_DEBOUNCE;
	ctx->hs_insert_det_delay = CHT_HS_INSERT_DET_DELAY;
	ctx->hs_remove_det_delay = CHT_HS_REMOVE_DET_DELAY;
	ctx->button_det_delay = CHT_BUTTON_DET_DELAY;
	ctx->hs_det_poll_intrvl = CHT_HS_DET_POLL_INTRVL;
	ctx->hs_det_retry = CHT_HS_DET_RETRY_COUNT;
	ctx->button_en_delay = CHT_BUTTON_EN_DELAY;
	ctx->process_button_events = false;
	//wake_lock_init(&ctx->jack_wake_lock, WAKE_LOCK_SUSPEND, "jack_wakelock");

	INIT_DELAYED_WORK(&ctx->hs_insert_work, cht_check_hs_insert_status);
	INIT_DELAYED_WORK(&ctx->hs_remove_work, cht_check_hs_remove_status);
	INIT_DELAYED_WORK(&ctx->hs_button_work, cht_check_hs_button_status);
	INIT_DELAYED_WORK(&ctx->hs_button_en_work, cht_enable_hs_button_events);

	mutex_init(&ctx->jack_mlock);

	ret = snd_soc_jack_new(codec, "Intel MID Audio Jack",
				   SND_JACK_HEADSET | SND_JACK_HEADPHONE | SND_JACK_BTN_0 |
				   SND_JACK_BTN_1 | SND_JACK_BTN_2, &ctx->jack);
	if (ret) {
		pr_err("jack creation failed\n");
		return ret;
	}

	snd_jack_set_key(ctx->jack.jack, SND_JACK_BTN_0, KEY_MEDIA);
	snd_jack_set_key(ctx->jack.jack, SND_JACK_BTN_1, BTN_1);
	snd_jack_set_key(ctx->jack.jack, SND_JACK_BTN_2, BTN_2);

	ret = snd_soc_jack_add_gpios(&ctx->jack, 1, &hs_gpio);
	if (ret) {
		pr_err("adding jack GPIO failed\n");
		return ret;
	}
*/

/*
 * 对应官方 cht_codec_init 的职责：注册 DAPM 路由、建立插孔检测、初始化 MCLK。
 * 与 rt5672 版的差别是去掉了 ASRC 时钟源选择——rt5659 没有 sel_asrc_clk_src()，
 * 官方 rt5659 板级驱动同样不做这一步。
 */
static int cht_codec_init(struct snd_soc_pcm_runtime *runtime)
{
	int ret;
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(runtime, 0);
	struct snd_soc_component *component = codec_dai->component;
	struct snd_soc_card *card = runtime->card;
	struct cht_mc_private *ctx = snd_soc_card_get_drvdata(card);

	if (devm_acpi_dev_add_driver_gpios(component->dev, cht_rt5659_gpios))
		dev_warn(runtime->dev, "Unable to add GPIO mapping table\n");

	/*
	 * FE↔BE 的 DAPM 桥接按 SSP 选择在此加入。返回值必须检查：
	 * 加失败会静默断开通路，最终只表现为 "no backend DAIs enabled"。
	 */
	if (ctx->use_ssp0)
		ret = snd_soc_dapm_add_routes(snd_soc_card_to_dapm(card), cht_audio_ssp0_map,
					      ARRAY_SIZE(cht_audio_ssp0_map));
	else
		ret = snd_soc_dapm_add_routes(snd_soc_card_to_dapm(card), cht_audio_ssp2_map,
					      ARRAY_SIZE(cht_audio_ssp2_map));
	if (ret) {
		dev_err(runtime->dev, "failed to add SSP DAPM routes: %d\n", ret);
		return ret;
	}

	snd_soc_dapm_init_bias_level(snd_soc_card_to_dapm(card), SND_SOC_BIAS_OFF);
	snd_soc_dapm_set_idle_bias(snd_soc_card_to_dapm(card), false);

	ret = snd_soc_card_jack_new_pins(card, "Headset",
					 SND_JACK_HEADSET | SND_JACK_BTN_0 |
					 SND_JACK_BTN_1 | SND_JACK_BTN_2,
					 &ctx->headset,
					 cht_bsw_headset_pins,
					 ARRAY_SIZE(cht_bsw_headset_pins));
	if (ret)
		return ret;

	snd_jack_set_key(ctx->headset.jack, SND_JACK_BTN_0, KEY_PLAYPAUSE);
	snd_jack_set_key(ctx->headset.jack, SND_JACK_BTN_1, KEY_VOLUMEUP);
	snd_jack_set_key(ctx->headset.jack, SND_JACK_BTN_2, KEY_VOLUMEDOWN);

	if (ctx->mclk) {
		/*
		 * The firmware might enable the clock at boot (this information
		 * may or may not be reflected in the enable clock register).
		 * To change the rate we must disable the clock first to cover
		 * these cases. Due to common clock framework restrictions that do
		 * not allow to disable a clock that has not been enabled, we
		 * need to enable the clock first.
		 */
		ret = clk_prepare_enable(ctx->mclk);
		if (!ret)
			clk_disable_unprepare(ctx->mclk);

		ret = clk_set_rate(ctx->mclk, CHT_PLAT_CLK_3_HZ);
		if (ret) {
			dev_err(runtime->dev, "unable to set MCLK rate\n");
			return ret;
		}
	}

	/*
	 * 预置 PLL 与 sysclk。c2c 链路（Codec AIF2 Port）的 hw_params 由 DAPM
	 * 在 PRE_PMU 里直接对 DAI 调用，可能早于 SSP2-Codec 的 hw_params；那时
	 * sysclk 还是 0，rt5659_hw_params() 会以 "Unsupported clock setting" 失败。
	 */
	if (codec_dai) {
		int clk_ret = snd_soc_dai_set_pll(codec_dai, 0, RT5659_PLL1_S_MCLK,
						  CHT_PLAT_CLK_3_HZ, 48000 * 512);

		if (clk_ret)
			dev_warn(runtime->dev, "cannot preset codec pll: %d\n", clk_ret);
		else
			snd_soc_dai_set_sysclk(codec_dai, RT5659_SCLK_S_PLL1,
					      48000 * 512, SND_SOC_CLOCK_IN);
	}

	/* Keep the voice call paths active during suspend. */
	snd_soc_dapm_ignore_suspend(snd_soc_component_to_dapm(component), "HPOL");
	snd_soc_dapm_ignore_suspend(snd_soc_component_to_dapm(component), "HPOR");
	snd_soc_dapm_ignore_suspend(snd_soc_component_to_dapm(component), "SPOL");
	snd_soc_dapm_ignore_suspend(snd_soc_component_to_dapm(component), "SPOR");

	snd_soc_dapm_enable_pin(snd_soc_card_to_dapm(card), "Headset Mic");
	snd_soc_dapm_enable_pin(snd_soc_card_to_dapm(card), "Headphone");
	snd_soc_dapm_enable_pin(snd_soc_card_to_dapm(card), "Ext Spk");
	snd_soc_dapm_enable_pin(snd_soc_card_to_dapm(card), "Int Mic");

	snd_soc_dapm_sync(snd_soc_card_to_dapm(card));

	/* Register the notifier before the codec queues the initial report. */
	ctx->jack_nb.notifier_call = cht_jack_notify;
	snd_soc_jack_notifier_register(&ctx->headset, &ctx->jack_nb);
	return rt5659_set_jack_detect(component, &ctx->headset);
}

static void cht_codec_exit(struct snd_soc_pcm_runtime *runtime)
{
	struct snd_soc_component *component = snd_soc_rtd_to_codec(runtime, 0)->component;
	struct cht_mc_private *ctx = snd_soc_card_get_drvdata(runtime->card);

	rt5659_set_jack_detect(component, NULL);
	snd_soc_jack_notifier_unregister(&ctx->headset, &ctx->jack_nb);
}

static int cht_codec_fixup(struct snd_soc_pcm_runtime *rtd,
				struct snd_pcm_hw_params *params)
{
	struct cht_mc_private *ctx = snd_soc_card_get_drvdata(rtd->card);
	struct snd_interval *rate = hw_param_interval(params,
			SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params,
						SNDRV_PCM_HW_PARAM_CHANNELS);
	// int ret, bits;

	pr_debug("Invoked %s for dailink %s\n", __func__, rtd->dai_link->name);

	/* The DSP will covert the FE rate to 48k, stereo, 24bits */
	rate->min = rate->max = 48000;
	channels->min = channels->max = 4;

	if (ctx->use_ssp0) {
		// set SSP0 to 16-bit
		params_set_format(params, SNDRV_PCM_FORMAT_S16_LE);
		// bits = 16;
	} else {
		// set SSP2 to 24-bit
		params_set_format(params, SNDRV_PCM_FORMAT_S24_LE);
		// bits = 24;
	}

	/*
	 * The default mode for the cpu-dai is TDM 4 slot. The default mode
	 * for the codec-dai is I2S. So we need to either set the cpu-dai to
	 * I2S mode to match the codec-dai, or set the codec-dai to TDM 4 slot
	 * (or program both to yet another mode).
	 * One board, the Lenovo Miix 2 10, uses not 1 but 2 codecs connected
	 * to SSP2. The second piggy-backed, output-only codec is inside the
	 * keyboard-dock (which has extra speakers). Unlike the main rt5672
	 * codec, we cannot configure this codec, it is hard coded to use
	 * 2 channel 24 bit I2S. For this to work we must use I2S mode on this
	 * board. Since we only support 2 channels anyways, there is no need
	 * for TDM on any cht-bsw-rt5659 designs. So we use I2S 2ch everywhere.
	 */
	 /*
	ret = snd_soc_dai_set_fmt(snd_soc_rtd_to_cpu(rtd, 0),
				  SND_SOC_DAIFMT_I2S     |
				  SND_SOC_DAIFMT_NB_NF   |
				  SND_SOC_DAIFMT_BP_FP);
	if (ret < 0) {
		dev_err(rtd->dev, "can't set format to I2S, err %d\n", ret);
		return ret;
	}

	ret = snd_soc_dai_set_tdm_slot(snd_soc_rtd_to_cpu(rtd, 0), 0x3, 0x3, 2, bits);
	if (ret < 0) {
		dev_err(rtd->dev, "can't set I2S config, err %d\n", ret);
		return ret;
	}
	*/
	return 0;
}

static int cht_aif1_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dapm_widget_list *list_1;
	struct snd_soc_dapm_widget *widget;
	int stream = 0;
	int paths, i;

	dev_dbg(rtd->dev, "%s runtime=%p\n", __func__, substream->runtime);

	paths = snd_soc_dapm_dai_get_connected_widgets(cpu_dai, stream, &list_1, NULL);
	dev_dbg(rtd->dev, "%d paths got\n", paths);

	for_each_dapm_widgets(list_1, i, widget) {
		dev_dbg(rtd->dev, "rt5659 path widget: name=%s, sname=%s\n",
			widget->name, widget->sname);
	}

	return snd_pcm_hw_constraint_single(substream->runtime,
			SNDRV_PCM_HW_PARAM_RATE, 48000);
}

static const struct snd_soc_ops cht_aif1_ops = {
	.startup = cht_aif1_startup,
};

static const struct snd_soc_ops cht_be_ssp2_ops = {
	.hw_params = cht_aif1_hw_params,
};

SND_SOC_DAILINK_DEF(dummy,
	DAILINK_COMP_ARRAY(COMP_DUMMY()));

SND_SOC_DAILINK_DEF(media,
	DAILINK_COMP_ARRAY(COMP_CPU("media-cpu-dai")));

SND_SOC_DAILINK_DEF(deepbuffer,
	DAILINK_COMP_ARRAY(COMP_CPU("deepbuffer-cpu-dai")));

SND_SOC_DAILINK_DEF(ssp2_port,
	DAILINK_COMP_ARRAY(COMP_CPU("ssp2-port")));
SND_SOC_DAILINK_DEF(ssp2_codec,
	DAILINK_COMP_ARRAY(COMP_CODEC(NULL,
					  "rt5659-aif1")));

SND_SOC_DAILINK_DEF(platform,
	DAILINK_COMP_ARRAY(COMP_PLATFORM("sst-mfld-platform")));

/*
 * DAC_REF is an internal RT5659 path from AIF1 RX to AIF2 TX, not an
 * external AIF1/AIF2 wire.  A codec-to-codec link between those two DAIs
 * creates the reverse AIF2 Capture -> AIF1 Playback edge and closes a
 * signal cycle.  DAPM then sees connected endpoints even with all PCMs
 * stopped.  Model the actual external I2S bus instead: AIF2 Capture
 * (codec transmitter / CPU side) -> left and right amplifier Playback.
 */
SND_SOC_DAILINK_DEF(rt5659_aif2_cpu,
	DAILINK_COMP_ARRAY(COMP_CPU("rt5659-aif2")));
SND_SOC_DAILINK_DEF(spk_codecs,
	DAILINK_COMP_ARRAY(COMP_CODEC("i2c-tfa9890:00", "tfa989x-hifi"),
			  COMP_CODEC("i2c-tfa9890:01", "tfa989x-hifi")));

static const struct snd_soc_pcm_stream nxp_tfa989x_params[] = {
	{
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rate_min = 48000,
	.rate_max = 48000,
	.channels_min = 2,
	.channels_max = 2,
	.rates = SNDRV_PCM_RATE_48000,
	.sig_bits = 16,
	},
};

enum {
	CHT_LINK_SSP = MERR_DPCM_DEEP_BUFFER + 1,
	CHT_LINK_AIF2_SPK,
};

static struct snd_soc_dai_link cht_dailink[] = {
	/* Front End DAI links */
	[MERR_DPCM_AUDIO] = {
		.name = "Audio Port",
		.stream_name = "Audio",
		.nonatomic = true,
		.dynamic = 1,
		.ops = &cht_aif1_ops,
		SND_SOC_DAILINK_REG(media, dummy, platform),
	},
	[MERR_DPCM_DEEP_BUFFER] = {
		.name = "Deep-Buffer Audio Port",
		.stream_name = "Deep-Buffer Audio",
		.nonatomic = true,
		.dynamic = 1,
		.playback_only = 1,
		.ops = &cht_aif1_ops,
		SND_SOC_DAILINK_REG(deepbuffer, dummy, platform),
	},

	/* Back End DAI links */
	[CHT_LINK_SSP] = {
		/* SSP2 - Codec */
		.name = "SSP2-Codec",
		.id = 0,
		.no_pcm = 1,
		.init = cht_codec_init,
		.exit = cht_codec_exit,
		.be_hw_params_fixup = cht_codec_fixup,
		.ops = &cht_be_ssp2_ops,
		SND_SOC_DAILINK_REG(ssp2_port, ssp2_codec, platform),
		.ignore_suspend = 1,
		.ignore_pmdown_time = 1,
	},
	[CHT_LINK_AIF2_SPK] = {
		.name = "RT5659 AIF2 Speakers",
		.stream_name = "RT5659 AIF2 Speaker Playback",
		.playback_only = 1,
		SND_SOC_DAILINK_REG(rt5659_aif2_cpu, spk_codecs),
		/* Amplifiers consume BCLK/LRCLK; AIF2 provides both clocks. */
		.dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
			SND_SOC_DAIFMT_CBC_CFC,
		.c2c_params = nxp_tfa989x_params,
		.num_c2c_params = 1,
	},
};

static int cht_suspend_pre(struct snd_soc_card *card)
{
	struct snd_soc_component *component;
	struct cht_mc_private *ctx = snd_soc_card_get_drvdata(card);

	for_each_card_components(card, component) {
		if (!strncmp(component->name,
				 ctx->codec_name, sizeof(ctx->codec_name))) {

			dev_dbg(component->dev, "disabling jack detect before going to suspend.\n");
			//rt5659_jack_suspend(component);
			break;
		}
	}
	return 0;
}

static int cht_resume_post(struct snd_soc_card *card)
{
	struct snd_soc_component *component;
	struct cht_mc_private *ctx = snd_soc_card_get_drvdata(card);

	for_each_card_components(card, component) {
		if (!strncmp(component->name,
				 ctx->codec_name, sizeof(ctx->codec_name))) {

			dev_dbg(component->dev, "enabling jack detect for resume.\n");
			//rt5659_jack_resume(component);
			break;
		}
	}

	return 0;
}

/* use space before codec name to simplify card ID, and simplify driver name */
#define SOF_CARD_NAME "bytcht rt5659" /* card name will be 'sof-bytcht rt5659' */
#define SOF_DRIVER_NAME "SOF"

#define CARD_NAME "cht-bsw-rt5659"
#define DRIVER_NAME NULL /* card name will be used for driver name */

/*
 * 两颗 TFA9890 共用同一份 codec component driver，实例间的 widget/kcontrol
 * 重名靠这里的 name_prefix 消解。左右归属只在此处声明，codec 驱动不参与。
 */
static struct snd_soc_codec_conf cht_tfa_codec_conf[] = {
	{ .dlc.name = "i2c-tfa9890:00", .name_prefix = "Left" },
	{ .dlc.name = "i2c-tfa9890:01", .name_prefix = "Right" },
};

static int cht_late_probe(struct snd_soc_card *card)
{
	struct snd_ctl_elem_value *value;
	struct snd_kcontrol *kcontrol, *left = NULL, *right = NULL;
	int ret;

	/*
	 * Component routes have already sampled the codec's reset defaults.
	 * A raw DIG_INF23_DATA write in link init changes the register but not
	 * the DAPM mux paths, leaving DAC_REF disconnected on a cold boot.
	 * Materialize the controls, then select Android's DAC_REF transmit
	 * source through DAPM so hardware, control cache and paths agree.
	 */
	ret = snd_soc_dapm_new_widgets(card);
	if (ret < 0)
		return ret;

	kcontrol = snd_soc_card_get_kcontrol(card, "IF2 ADC Mux");
	if (!kcontrol)
		return -ENODEV;

	/*
	 * The bypass codec clears CHSA on both amps. Route the stereo pair
	 * before the first PCM open, even without userspace UCM. The factory
	 * DSP backend has no Amp Input muxes and owns its channel routing.
	 */
	if (IS_ENABLED(CONFIG_SND_SOC_TFA989X) &&
	    !IS_ENABLED(CONFIG_SND_SOC_TFA98XX_XIAOMI) &&
	    dmi_match(DMI_SYS_VENDOR, "Xiaomi Inc") &&
	    dmi_match(DMI_PRODUCT_NAME, "Mipad2")) {
		left = snd_soc_card_get_kcontrol(card, "Left Amp Input");
		right = snd_soc_card_get_kcontrol(card, "Right Amp Input");
		if (!left || !right)
			return -ENODEV;
	}

	value = kzalloc(sizeof(*value), GFP_KERNEL);
	if (!value)
		return -ENOMEM;
	value->value.enumerated.item[0] = 2; /* DAC_REF */
	ret = snd_soc_dapm_put_enum_double(kcontrol, value);
	if (ret < 0 || !left)
		goto out;

	value->value.enumerated.item[0] = 0; /* Left */
	ret = snd_soc_dapm_put_enum_double(left, value);
	if (ret < 0)
		goto out;

	value->value.enumerated.item[0] = 1; /* Right */
	ret = snd_soc_dapm_put_enum_double(right, value);
out:
	kfree(value);
	return ret < 0 ? ret : 0;
}

/* SoC card */
static const struct snd_soc_card snd_soc_card_cht = {
	.owner = THIS_MODULE,
	.num_links = ARRAY_SIZE(cht_dailink),
	.dapm_widgets = cht_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(cht_dapm_widgets),
	.dapm_routes = cht_audio_map,
	.num_dapm_routes = ARRAY_SIZE(cht_audio_map),
	.controls = cht_mc_controls,
	.num_controls = ARRAY_SIZE(cht_mc_controls),
	.codec_conf = cht_tfa_codec_conf,
	.num_configs = ARRAY_SIZE(cht_tfa_codec_conf),
	.suspend_pre = cht_suspend_pre,
	.resume_post = cht_resume_post,
	.late_probe = cht_late_probe,
};


static void cht_rt5659_configure_links(struct snd_soc_card *card,
				       struct cht_mc_private *drv,
				       const char *platform_name)
{
	struct snd_soc_dai_link *link;
	int i;

	drv->dsp_platform = platform[0];
	if (platform_name)
		drv->dsp_platform.name = platform_name;

	for_each_card_prelinks(card, i, link) {
		/* AIF2 drives the amplifiers directly, without a PCM platform. */
		if (link->num_platforms)
			link->platforms = &drv->dsp_platform;
	}

	drv->ssp_cpu = ssp2_port[0];
	if (drv->use_ssp0)
		drv->ssp_cpu.dai_name = "ssp0-port";
	drv->ssp_codec = ssp2_codec[0];
	drv->ssp_codec.name = drv->codec_name;
	drv->speaker_cpu = rt5659_aif2_cpu[0];
	drv->speaker_cpu.name = drv->codec_name;

	card->dai_link[CHT_LINK_SSP].cpus = &drv->ssp_cpu;
	card->dai_link[CHT_LINK_SSP].codecs = &drv->ssp_codec;
	card->dai_link[CHT_LINK_AIF2_SPK].cpus = &drv->speaker_cpu;
}

static int snd_cht_mc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct snd_soc_acpi_mach *mach = dev_get_platdata(dev);
	struct snd_soc_card *card;
	struct cht_mc_private *drv;
	struct device *codec_dev;
	const char *platform_name;
	bool mipad2;
	int ret;

	if (!mach)
		return -EINVAL;

	drv = devm_kzalloc(dev, sizeof(*drv), GFP_KERNEL);
	if (!drv)
		return -ENOMEM;

	mipad2 = dmi_match(DMI_SYS_VENDOR, "Xiaomi Inc") &&
		 dmi_match(DMI_PRODUCT_NAME, "Mipad2");
	codec_dev = cht_rt5659_find_codec(mipad2);
	if (IS_ERR(codec_dev))
		return dev_err_probe(dev, PTR_ERR(codec_dev),
				     "finding RT5659 I2C client\n");

	ret = strscpy(drv->codec_name, dev_name(codec_dev), sizeof(drv->codec_name));
	put_device(codec_dev);
	if (ret < 0)
		return dev_err_probe(dev, ret, "copying RT5659 device name\n");

	card = devm_kmemdup(dev, &snd_soc_card_cht, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;
	card->dai_link = devm_kmemdup(dev, cht_dailink, sizeof(cht_dailink),
				      GFP_KERNEL);
	if (!card->dai_link)
		return -ENOMEM;

	platform_name = mach->mach_params.platform;
	if (platform_name) {
		platform_name = devm_kstrdup(dev, platform_name, GFP_KERNEL);
		if (!platform_name)
			return -ENOMEM;
	}

	card->dev = dev;
	drv->use_ssp0 = soc_intel_is_byt() && mach->mach_params.acpi_ipc_irq_index == 0;
	cht_rt5659_configure_links(card, drv, platform_name);

	drv->mclk = devm_clk_get(dev, "pmc_plt_clk_3");
	if (IS_ERR(drv->mclk))
		return dev_err_probe(dev, PTR_ERR(drv->mclk),
				     "getting pmc_plt_clk_3\n");
	snd_soc_card_set_drvdata(card, drv);

	if (snd_soc_acpi_sof_parent(dev)) {
		card->name = SOF_CARD_NAME;
		card->driver_name = SOF_DRIVER_NAME;
		dev->driver->pm = &snd_soc_pm_ops;
	} else {
		card->name = CARD_NAME;
		card->driver_name = DRIVER_NAME;
	}

	ret = devm_snd_soc_register_card(dev, card);
	if (ret)
		return dev_err_probe(dev, ret, "registering RT5659 machine card\n");

	platform_set_drvdata(pdev, card);
	return 0;
}

static struct platform_driver snd_cht_mc_driver = {
	.driver = {
		.name = "cht-bsw-rt5659",
	},
	.probe = snd_cht_mc_probe,
};

static int __init snd_cht_mc_init(void)
{
	return platform_driver_register(&snd_cht_mc_driver);
}
late_initcall(snd_cht_mc_init);

static void __exit snd_cht_mc_exit(void)
{
	platform_driver_unregister(&snd_cht_mc_driver);
}
module_exit(snd_cht_mc_exit);

// module_platform_driver(snd_cht_mc_driver);

MODULE_DESCRIPTION("ASoC Intel(R) Baytrail CR Machine driver");
MODULE_AUTHOR("Subhransu S. Prusty, Mengdong Lin");
MODULE_LICENSE("GPL v2");
MODULE_ALIAS("platform:cht-bsw-rt5659");
