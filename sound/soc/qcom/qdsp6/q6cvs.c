// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2012-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2020, Stephan Gerhold

#include <linux/module.h>
#include <linux/of.h>
#include <linux/soc/qcom/apr.h>
#include "q6cvs.h"
#include "q6voice-common.h"

#define VSS_ISTREAM_CMD_CREATE_PASSIVE_CONTROL_SESSION	0x00011140

struct vss_istream_cmd_create_passive_control_session_cmd {
	struct apr_hdr hdr;

	/* A variable-sized stream name. */
	char name[20];
} __packed;

#define VSS_IRECORD_CMD_START			0x000112BE
#define VSS_IRECORD_CMD_STOP			0x00011237
#define VSS_IRECORD_PORT_ID_DEFAULT		0xFFFF
#define VSS_IRECORD_TAP_POINT_NONE		0x00010F78
#define VSS_IRECORD_TAP_POINT_STREAM_END	0x00010F79
#define VSS_IRECORD_MODE_TX_RX_STEREO		0x00010F7A

struct vss_irecord_cmd_start_cmd {
	struct apr_hdr hdr;

	u32 rx_tap_point;
	u32 tx_tap_point;
	/* AFE port; DEFAULT uses the pseudo ports 0x8003 (Rx) and 0x8004 (Tx) */
	u16 port_id;
	/* Ignored with the default port */
	u32 mode;
} __packed;

#define VSS_IPLAYBACK_CMD_START			0x000112BD
#define VSS_IPLAYBACK_CMD_STOP			0x00011239
#define VSS_IPLAYBACK_PORT_ID_VOICE		0x8005

struct vss_iplayback_cmd_start_cmd {
	struct apr_hdr hdr;

	u16 port_id;
} __packed;

struct q6voice_session *q6cvs_session_create(enum q6voice_path_type path,
					     const char *session_name)
{
	struct vss_istream_cmd_create_passive_control_session_cmd cmd;

	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = VSS_ISTREAM_CMD_CREATE_PASSIVE_CONTROL_SESSION;

	memset(cmd.name, 0, sizeof(cmd.name));
	strscpy(cmd.name, session_name, sizeof(cmd.name));

	return q6voice_session_create(Q6VOICE_SERVICE_CVS, path, &cmd.hdr);
}
EXPORT_SYMBOL_GPL(q6cvs_session_create);

int q6cvs_record(struct q6voice_session *cvs, bool rx, bool tx)
{
	struct vss_irecord_cmd_start_cmd cmd;
	struct apr_pkt stop;

	if (!rx && !tx) {
		stop.hdr.pkt_size = APR_HDR_SIZE;
		stop.hdr.opcode = VSS_IRECORD_CMD_STOP;
		return q6voice_common_send(cvs, &stop.hdr);
	}

	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = VSS_IRECORD_CMD_START;
	cmd.rx_tap_point = rx ? VSS_IRECORD_TAP_POINT_STREAM_END :
				VSS_IRECORD_TAP_POINT_NONE;
	cmd.tx_tap_point = tx ? VSS_IRECORD_TAP_POINT_STREAM_END :
				VSS_IRECORD_TAP_POINT_NONE;
	cmd.port_id = VSS_IRECORD_PORT_ID_DEFAULT;
	cmd.mode = VSS_IRECORD_MODE_TX_RX_STEREO;

	return q6voice_common_send(cvs, &cmd.hdr);
}
EXPORT_SYMBOL_GPL(q6cvs_record);

int q6cvs_playback(struct q6voice_session *cvs, bool state)
{
	struct vss_iplayback_cmd_start_cmd cmd;

	if (!state) {
		cmd.hdr.pkt_size = APR_HDR_SIZE;
		cmd.hdr.opcode = VSS_IPLAYBACK_CMD_STOP;
		return q6voice_common_send(cvs, &cmd.hdr);
	}

	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = VSS_IPLAYBACK_CMD_START;
	cmd.port_id = VSS_IPLAYBACK_PORT_ID_VOICE;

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
MODULE_LICENSE("GPL v2");
