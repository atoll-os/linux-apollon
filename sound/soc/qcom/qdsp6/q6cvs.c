// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2012-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2020, Stephan Gerhold

#include <linux/module.h>
#include <linux/of.h>
#include <linux/soc/qcom/apr.h>
#include "q6cvs.h"
#include "q6voice-common.h"

#define VSS_ISTREAM_CMD_CREATE_PASSIVE_CONTROL_SESSION	0x00011140
#define VSS_IVOLUME_CMD_MUTE_V2				0x0001138B
#define VSS_IRECORD_CMD_START				0x000112BE
#define VSS_IRECORD_CMD_STOP				0x00011237
#define VSS_IPLAYBACK_CMD_START				0x000112BD
#define VSS_IPLAYBACK_CMD_STOP				0x00011239

#define VSS_IRECORD_TAP_POINT_NONE			0x00010F78
#define VSS_IRECORD_TAP_POINT_STREAM_END		0x00010F79
#define VSS_IRECORD_MODE_TX_RX_MIXING			0x00010F7B
/* the DSP's own choice: AFE port 0x8003 for the received voice, 0x8005 for playback */
#define VSS_PORT_ID_DEFAULT				0xFFFF

struct vss_istream_cmd_create_passive_control_session_cmd {
	struct apr_hdr hdr;
	char name[20];
} __packed;

struct vss_ivolume_cmd_mute_v2_cmd {
	struct apr_hdr hdr;
	u16 direction;
	u16 mute_flag;
	u16 ramp_duration_ms;
} __packed;

struct vss_irecord_cmd_start {
	struct apr_hdr hdr;
	u32 rx_tap_point;
	u32 tx_tap_point;
	u16 port_id;
	u32 mode;
} __packed;

struct vss_iplayback_cmd_start {
	struct apr_hdr hdr;
	u16 port_id;
} __packed;

struct q6voice_session *q6cvs_session_create(enum q6voice_path_type path)
{
	struct vss_istream_cmd_create_passive_control_session_cmd cmd = {};
	const char *name = q6voice_session_name(path);

	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = VSS_ISTREAM_CMD_CREATE_PASSIVE_CONTROL_SESSION;
	if (name)
		strscpy(cmd.name, name, sizeof(cmd.name));

	return q6voice_session_create(Q6VOICE_SERVICE_CVS, path, &cmd.hdr);
}
EXPORT_SYMBOL_GPL(q6cvs_session_create);

int q6cvs_set_mute(struct q6voice_session *cvs, bool tx, bool mute)
{
	struct vss_ivolume_cmd_mute_v2_cmd cmd = {};

	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = VSS_IVOLUME_CMD_MUTE_V2;
	cmd.direction = tx ? 0 : 1;
	cmd.mute_flag = mute;

	return q6voice_common_send(cvs, &cmd.hdr);
}
EXPORT_SYMBOL_GPL(q6cvs_set_mute);

static int q6cvs_simple_cmd(struct q6voice_session *cvs, u32 opcode)
{
	struct apr_hdr hdr = {
		.pkt_size = sizeof(hdr),
		.opcode = opcode,
	};

	return q6voice_common_send(cvs, &hdr);
}

/* copy the voice received from the far end to the in-call record port */
int q6cvs_record(struct q6voice_session *cvs, bool start)
{
	struct vss_irecord_cmd_start cmd = {};

	if (!start)
		return q6cvs_simple_cmd(cvs, VSS_IRECORD_CMD_STOP);

	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = VSS_IRECORD_CMD_START;
	cmd.rx_tap_point = VSS_IRECORD_TAP_POINT_STREAM_END;
	cmd.tx_tap_point = VSS_IRECORD_TAP_POINT_NONE;
	cmd.port_id = VSS_PORT_ID_DEFAULT;
	cmd.mode = VSS_IRECORD_MODE_TX_RX_MIXING;

	return q6voice_common_send(cvs, &cmd.hdr);
}
EXPORT_SYMBOL_GPL(q6cvs_record);

/* mix what the in-call music port plays into the voice sent to the far end */
int q6cvs_playback(struct q6voice_session *cvs, bool start)
{
	struct vss_iplayback_cmd_start cmd = {};

	if (!start)
		return q6cvs_simple_cmd(cvs, VSS_IPLAYBACK_CMD_STOP);

	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = VSS_IPLAYBACK_CMD_START;
	cmd.port_id = VSS_PORT_ID_DEFAULT;

	return q6voice_common_send(cvs, &cmd.hdr);
}
EXPORT_SYMBOL_GPL(q6cvs_playback);

static int q6cvs_probe(struct apr_device *adev)
{
	return q6voice_common_probe(adev, Q6VOICE_SERVICE_CVS);
}

static const struct of_device_id q6cvs_device_id[]  = {
	{ .compatible = "qcom,q6cvs" },
	{},
};
MODULE_DEVICE_TABLE(of, q6cvs_device_id);

static struct apr_driver qcom_q6cvs_driver = {
	.probe = q6cvs_probe,
	.remove = q6voice_common_remove,
	.callback = q6voice_common_callback,
	.driver = {
		.name = "qcom-q6cvs",
		.of_match_table = of_match_ptr(q6cvs_device_id),
	},
};

module_apr_driver(qcom_q6cvs_driver);

MODULE_AUTHOR("Stephan Gerhold <stephan@gerhold.net>");
MODULE_DESCRIPTION("Q6 Core Voice Stream");
MODULE_LICENSE("GPL");
