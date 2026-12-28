// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2020, Linaro Limited

#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <linux/soundwire/sdw.h>
#include <sound/jack.h>
#include <linux/input-event-codes.h>
#include "qdsp6/q6afe.h"
#include "common.h"
#include "usb_offload_utils.h"
#include "sdw.h"

#define MI2S_BCLK_RATE		1536000
#define TDM_BCLK_RATE		12288000
/* TERT TDM amps run at 96 kHz: their protection tuning is made for that rate */
#define TERT_TDM_RATE		96000
#define TERT_TDM_BCLK_RATE	24576000

static unsigned int tdm_slot_offset[8] = {0, 4, 8, 12, 16, 20, 24, 28};

struct sm8250_snd_data {
	bool stream_prepared[AFE_PORT_MAX];
	struct snd_soc_card *card;
	struct snd_soc_jack jack;
	struct snd_soc_jack usb_offload_jack;
	bool usb_offload_jack_setup;
	struct snd_soc_jack dp_jack;
	bool jack_setup;
	unsigned int tx3_channels;
	unsigned int tert_tdm_users;
};

static int sm8250_snd_init(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	switch (cpu_dai->id) {
	case DISPLAY_PORT_RX:
		return qcom_snd_dp_jack_setup(rtd, &data->dp_jack, 0);
	case USB_RX:
		return qcom_snd_usb_offload_jack_setup(rtd, &data->usb_offload_jack,
						       &data->usb_offload_jack_setup);
	default:
		return qcom_snd_wcd_jack_setup(rtd, &data->jack, &data->jack_setup);
	}
}

static void sm8250_snd_exit(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	if (cpu_dai->id == USB_RX)
		qcom_snd_usb_offload_jack_remove(rtd,
						 &data->usb_offload_jack_setup);

}

static int sm8250_tdm_snd_hw_params(struct snd_pcm_substream *substream,
					struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai;

	int ret = 0;
	int channels, slots, slot_width, j;

	channels = params_channels(params);
	slots = 8;
	slot_width = 32;

	/*
	 * TERT TDM RX_1: the vendor ultrasound port, mono in slot 2 next to
	 * the amps' slots 0 and 1; no codec of its own (the earpiece amp
	 * takes slot 2 as its second input, set up by the RX_0 link)
	 */
	if (cpu_dai->id == TERTIARY_TDM_RX_1) {
		ret = snd_soc_dai_set_tdm_slot(cpu_dai, 0, 0x04, slots, slot_width);
		if (ret < 0)
			return ret;
		return snd_soc_dai_set_channel_map(cpu_dai, 0, NULL, 1,
						   &tdm_slot_offset[2]);
	}

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
	  ret = snd_soc_dai_set_tdm_slot(cpu_dai, 0, 0x03,
	                  slots, slot_width);
	  if (ret < 0) {
	          dev_err(rtd->dev, "%s: failed to set tdm slot, err:%d\n",
	                          __func__, ret);
	          goto end;
	  }

	  ret = snd_soc_dai_set_channel_map(cpu_dai, 0, NULL,
	                  channels, tdm_slot_offset);
	  if (ret < 0) {
	          dev_err(rtd->dev, "%s: failed to set channel map, err:%d\n",
	                          __func__, ret);
	          goto end;
	  }

	  /*
	   * one mono amp per TDM slot, in codec order; amp slots count in
	   * sample widths. The first amp (earpiece) also gets slot 2 as its
	   * second input (ASPRX2), where TERT TDM RX_1 puts the ultrasound;
	   * it is only mixed in when "DSP RX2 Source" selects ASPRX2.
	   */
	  for_each_rtd_codec_dais(rtd, j, codec_dai) {
		  unsigned int rx_slots[2] = {
			  j * slot_width / params_width(params),
			  2 * slot_width / params_width(params),
		  };

		  ret = snd_soc_dai_set_channel_map(codec_dai, 0, NULL,
						    j == 0 ? 2 : 1, rx_slots);
		  if (ret < 0 && ret != -ENOTSUPP) {
			  dev_err(rtd->dev, "%s: failed to set codec channel map, err:%d\n",
				  __func__, ret);
			  goto end;
		  }
		  ret = 0;
	  }
	} else {
	   ret = snd_soc_dai_set_tdm_slot(cpu_dai, 0xf, 0,
	                    slots, slot_width);
	   if (ret < 0) {
	      dev_err(rtd->dev, "%s: failed to set tdm slot, err:%d\n",
	              __func__, ret);
	      goto end;
	    }

	   ret = snd_soc_dai_set_channel_map(cpu_dai, channels,
	                    tdm_slot_offset, 0, NULL);
	   if (ret < 0) {
	      dev_err(rtd->dev, "%s: failed to set channel map, err:%d\n",
	              __func__, ret);
	      goto end;
	   }
	}

end:
	return ret;
}

static int sm8250_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				     struct snd_pcm_hw_params *params)
{
	struct snd_interval *rate = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	if (cpu_dai->id == TERTIARY_TDM_RX_0 || cpu_dai->id == TERTIARY_TDM_RX_1 ||
	    cpu_dai->id == TX_CODEC_DMA_TX_4)
		rate->min = rate->max = TERT_TDM_RATE;
	else
		rate->min = rate->max = 48000;
	/* one mic per decimator: mono for recording, both mics for voice */
	if (cpu_dai->id == TX_CODEC_DMA_TX_3)
		channels->min = channels->max = data->tx3_channels;
	/* the ultrasound ports (vendor proximity): mono, 96 kHz */
	else if (cpu_dai->id == TERTIARY_TDM_RX_1 || cpu_dai->id == TX_CODEC_DMA_TX_4)
		channels->min = channels->max = 1;
	/* one voice each way */
	else if (cpu_dai->id == INCALL_RECORD_RX || cpu_dai->id == INCALL_MUSIC_TX)
		channels->min = channels->max = 1;
	else
		channels->min = channels->max = 2;
	/*
	 * the ADSP's ultrasound engine writes 24 bit samples whatever its
	 * playback port is set to: at 16 bit it comes out as loud noise
	 */
	if (cpu_dai->id == TERTIARY_TDM_RX_1) {
		snd_mask_none(fmt);
		snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S24_LE);
	} else {
		snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);
	}

	return 0;
}

/*
 * RX_0 and RX_1 run off one bit clock. The ADSP keeps it going, and itself
 * awake, until told otherwise: stop it with the last stream. Startup and
 * shutdown of the back ends are serialised by the card's DPCM mutex.
 */
static void sm8250_tert_tdm_clk_get(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	data->tert_tdm_users++;
	snd_soc_dai_set_sysclk(snd_soc_rtd_to_cpu(rtd, 0),
			       Q6AFE_LPASS_CLK_ID_TER_TDM_IBIT,
			       TERT_TDM_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
}

static void sm8250_tert_tdm_clk_put(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	if (--data->tert_tdm_users)
		return;
	snd_soc_dai_set_sysclk(snd_soc_rtd_to_cpu(rtd, 0),
			       Q6AFE_LPASS_CLK_ID_TER_TDM_IBIT,
			       0, SNDRV_PCM_STREAM_PLAYBACK);
}

static int sm8250_snd_startup(struct snd_pcm_substream *substream)
{
	unsigned int fmt = SND_SOC_DAIFMT_BP_FP;
	unsigned int codec_dai_fmt = SND_SOC_DAIFMT_BC_FC;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);
	int ret,j;

	switch (cpu_dai->id) {
	case PRIMARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case SECONDARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case TERTIARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_TER_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case QUINARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_QUI_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case TERTIARY_TDM_RX_1:
		/* same interface and bit clock as RX_0; no codec */
		sm8250_tert_tdm_clk_get(rtd);
		break;
	case TERTIARY_TDM_RX_0:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_DSP_A;
		sm8250_tert_tdm_clk_get(rtd);

		for_each_rtd_codec_dais(rtd, j, codec_dai) {
			ret = snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
			/* amp PLL reference: clock id 0 is the bit clock (CS35L41_CLKID_SCLK) */
			snd_soc_component_set_sysclk(codec_dai->component, 0, 0,
						     TERT_TDM_BCLK_RATE, SND_SOC_CLOCK_IN);
			if (ret < 0) {
				dev_err(rtd->dev, "TDM fmt err:%d\n", ret);
				sm8250_tert_tdm_clk_put(rtd);
				return ret;
			}
		}
		break;
	case PRIMARY_TDM_RX_0:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_DSP_A;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_PRI_TDM_IBIT                           ,
			TDM_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);

		for_each_rtd_codec_dais(rtd, j, codec_dai) {
			ret = snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
			snd_soc_dai_set_sysclk(codec_dai, 0, TDM_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
			if (ret < 0) {
				dev_err(rtd->dev, "TDM fmt err:%d\n", ret);
				return ret;
			}
		}
		break;

	default:
		break;
	}

	return qcom_snd_sdw_startup(substream);
}

static void sm8250_snd_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);

	switch (snd_soc_rtd_to_cpu(rtd, 0)->id) {
	case TERTIARY_TDM_RX_0:
	case TERTIARY_TDM_RX_1:
		sm8250_tert_tdm_clk_put(rtd);
		break;
	}

	qcom_snd_sdw_shutdown(substream);
}

static int sm8250_snd_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	switch (cpu_dai->id) {
	case PRIMARY_TDM_RX_0 ... QUINARY_TDM_TX_7:
		return sm8250_tdm_snd_hw_params(substream, params);
	case TX_CODEC_DMA_TX_4: {
		/* the ultrasound mic: tx macro decimator 2 is DMA channel 2 */
		const unsigned int mask = BIT(2);

		return snd_soc_dai_set_channel_map(cpu_dai, 1, &mask, 0, NULL);
	}
	}

	return 0;
}

static int sm8250_snd_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	return qcom_snd_sdw_prepare(substream, &data->stream_prepared[cpu_dai->id]);
}

static int sm8250_snd_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	return qcom_snd_sdw_hw_free(substream, &data->stream_prepared[cpu_dai->id]);
}

static const struct snd_soc_ops sm8250_be_ops = {
	.startup = sm8250_snd_startup,
	.shutdown = sm8250_snd_shutdown,
	.hw_params = sm8250_snd_hw_params,
	.hw_free = sm8250_snd_hw_free,
	.prepare = sm8250_snd_prepare,
};

static void sm8250_add_be_ops(struct snd_soc_card *card)
{
	struct snd_soc_dai_link *link;
	int i;

	for_each_card_prelinks(card, i, link) {
		if (link->no_pcm == 1) {
			link->init = sm8250_snd_init;
			link->exit = sm8250_snd_exit;
			link->be_hw_params_fixup = sm8250_be_hw_params_fixup;
			link->ops = &sm8250_be_ops;
		}
	}
}

static const char *const sm8250_tx3_channels_text[] = { "One", "Two" };
static SOC_ENUM_SINGLE_EXT_DECL(sm8250_tx3_channels_enum, sm8250_tx3_channels_text);

static int sm8250_tx3_channels_get(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(card);

	ucontrol->value.enumerated.item[0] = data->tx3_channels - 1;

	return 0;
}

static int sm8250_tx3_channels_put(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(card);
	unsigned int channels = ucontrol->value.enumerated.item[0] + 1;

	if (channels > ARRAY_SIZE(sm8250_tx3_channels_text))
		return -EINVAL;
	if (channels == data->tx3_channels)
		return 0;
	data->tx3_channels = channels;

	return 1;
}

/* applied at the next back end hw_params, as the vendor "TX_CDC_DMA_TX_3 Channels" */
static const struct snd_kcontrol_new sm8250_controls[] = {
	SOC_ENUM_EXT("TX_CODEC_DMA_TX_3 Channels", sm8250_tx3_channels_enum,
		     sm8250_tx3_channels_get, sm8250_tx3_channels_put),
};

/*
 * Xiaomi Mi 10T: above 0 dB the earpiece amp distorts the ultrasound of the
 * proximity sensor into a buzz one can hear. Cards without the control are
 * left alone. snd_soc_limit_volume() refuses controls like this one, whose
 * minimum is a register value above its number of steps.
 */
#define RCV_DIGITAL_0DB		817

static int sm8250_late_probe(struct snd_soc_card *card)
{
	struct snd_kcontrol *kctl;

	kctl = snd_soc_card_get_kcontrol(card, "RCV Digital PCM Volume");
	if (kctl) {
		struct soc_mixer_control *mc =
			(struct soc_mixer_control *)kctl->private_value;

		mc->platform_max = RCV_DIGITAL_0DB;
	}

	return 0;
}

static int sm8250_platform_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card;
	struct sm8250_snd_data *data;
	struct device *dev = &pdev->dev;
	int ret;

	card = devm_kzalloc(dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;

	card->owner = THIS_MODULE;
	/* Allocate the private data */
	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	card->dev = dev;
	dev_set_drvdata(dev, card);
	snd_soc_card_set_drvdata(card, data);
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;

	card->driver_name = of_device_get_match_data(dev);
	data->tx3_channels = 1;
	card->controls = sm8250_controls;
	card->num_controls = ARRAY_SIZE(sm8250_controls);
	card->late_probe = sm8250_late_probe;
	sm8250_add_be_ops(card);
	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id snd_sm8250_dt_match[] = {
	{ .compatible = "fairphone,fp4-sndcard", .data = "sm7225" },
	{ .compatible = "fairphone,fp5-sndcard", .data = "qcm6490" },
	{ .compatible = "qcom,qrb2210-sndcard", .data = "qcm2290" },
	{ .compatible = "qcom,qrb4210-rb2-sndcard", .data = "sm4250" },
	{ .compatible = "qcom,qrb5165-rb5-sndcard", .data = "sm8250" },
	{ .compatible = "qcom,sm8250-sndcard", .data = "sm8250" },
	{}
};

MODULE_DEVICE_TABLE(of, snd_sm8250_dt_match);

static struct platform_driver snd_sm8250_driver = {
	.probe  = sm8250_platform_probe,
	.driver = {
		.name = "snd-sm8250",
		.of_match_table = snd_sm8250_dt_match,
	},
};
module_platform_driver(snd_sm8250_driver);
MODULE_AUTHOR("Srinivas Kandagatla <srinivas.kandagatla@linaro.org");
MODULE_DESCRIPTION("SM8250 ASoC Machine Driver");
MODULE_LICENSE("GPL");
