// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2012-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2020, Stephan Gerhold

#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/soc/qcom/apr.h>
#include "q6mvm.h"
#include "q6voice-common.h"

#define VSS_IMVM_CMD_CREATE_PASSIVE_CONTROL_SESSION	0x000110FF

struct vss_imvm_cmd_create_control_session_cmd {
	struct apr_hdr hdr;

	/* A variable-sized stream name. */
	char name[20];
} __packed;

#define VSS_IMVM_CMD_SET_POLICY_DUAL_CONTROL		0x00011327

/* This command is required to let MVM know who is in control of session. */
struct vss_imvm_cmd_set_policy_dual_control_cmd {
	struct apr_hdr hdr;

	/* Set to TRUE to enable modem state machine control */
	bool enable;
} __packed;

#define VSS_IMVM_CMD_ATTACH_VOCPROC			0x0001123E
#define VSS_IMVM_CMD_DETACH_VOCPROC			0x0001123F

/*
 * Attach/detach a vocproc to the MVM.
 * The MVM will symmetrically connect/disconnect this vocproc
 * to/from all the streams currently attached to it.
 */
struct vss_imvm_cmd_attach_vocproc_cmd {
	struct apr_hdr hdr;

	/* Handle of vocproc being attached. */
	u16 handle;
} __packed;

#define VSS_IMVM_CMD_START_VOICE			0x00011190
#define VSS_IMVM_CMD_STOP_VOICE				0x00011192

#define VSS_IPKTEXG_CMD_SET_MAILBOX_MEMORY_CONFIG	0x0001333B

/* vocoder packet memory shared with an external PCIe modem */
struct vss_ipktexg_cmd_set_mailbox_memory_config_cmd {
	struct apr_hdr hdr;

	/* IOVA of the mailbox memory for the ADSP */
	u64 mailbox_mem_address_adsp;
	/* IOVA of the mailbox memory for the PCIe device */
	u64 mailbox_mem_address_pcie;
	u32 mem_size;
} __packed;

static DEFINE_MUTEX(q6mvm_mailbox_lock);
static struct {
	dma_addr_t adsp;
	dma_addr_t pcie;
	size_t size;
	int (*wake)(bool on);
} q6mvm_mailbox;


static int q6mvm_set_dual_control(struct q6voice_session *mvm)
{
	struct vss_imvm_cmd_set_policy_dual_control_cmd cmd;

	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = VSS_IMVM_CMD_SET_POLICY_DUAL_CONTROL;

	cmd.enable = true;

	return q6voice_common_send(mvm, &cmd.hdr);
}

/* the modem sets up packet exchange at call setup: the ADSP must already know the mailbox */
int q6mvm_send_mailbox_config(void)
{
	struct vss_ipktexg_cmd_set_mailbox_memory_config_cmd cmd;
	int ret = 0;

	mutex_lock(&q6mvm_mailbox_lock);
	if (q6mvm_mailbox.size) {
		cmd.hdr.pkt_size = sizeof(cmd);
		cmd.hdr.opcode = VSS_IPKTEXG_CMD_SET_MAILBOX_MEMORY_CONFIG;
		cmd.mailbox_mem_address_adsp = q6mvm_mailbox.adsp;
		cmd.mailbox_mem_address_pcie = q6mvm_mailbox.pcie;
		cmd.mem_size = q6mvm_mailbox.size;
		ret = q6voice_common_send_service(Q6VOICE_SERVICE_MVM, &cmd.hdr);
	}
	mutex_unlock(&q6mvm_mailbox_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(q6mvm_send_mailbox_config);

void q6mvm_set_mailbox(dma_addr_t adsp, dma_addr_t pcie, size_t size)
{
	mutex_lock(&q6mvm_mailbox_lock);
	q6mvm_mailbox.adsp = adsp;
	q6mvm_mailbox.pcie = pcie;
	q6mvm_mailbox.size = size;
	mutex_unlock(&q6mvm_mailbox_lock);

	if (size && q6mvm_send_mailbox_config())
		pr_warn("q6mvm: mailbox memory config failed\n");
}
EXPORT_SYMBOL_GPL(q6mvm_set_mailbox);

void q6mvm_set_wake(int (*wake)(bool on))
{
	mutex_lock(&q6mvm_mailbox_lock);
	q6mvm_mailbox.wake = wake;
	mutex_unlock(&q6mvm_mailbox_lock);
}
EXPORT_SYMBOL_GPL(q6mvm_set_wake);

/* keep the external modem awake for the duration of a call */
int q6mvm_wake(bool on)
{
	int ret = 0;

	mutex_lock(&q6mvm_mailbox_lock);
	if (q6mvm_mailbox.wake)
		ret = q6mvm_mailbox.wake(on);
	mutex_unlock(&q6mvm_mailbox_lock);

	return ret;
}
EXPORT_SYMBOL_GPL(q6mvm_wake);

struct q6voice_session *q6mvm_session_create(enum q6voice_path_type path)
{
	struct vss_imvm_cmd_create_control_session_cmd cmd;
	struct q6voice_session *mvm;
	const char *session_name;
	int ret;

	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = VSS_IMVM_CMD_CREATE_PASSIVE_CONTROL_SESSION;

	session_name = q6voice_session_name(path);
	if (session_name)
		strscpy(cmd.name, session_name, sizeof(cmd.name));

	mvm = q6voice_session_create(Q6VOICE_SERVICE_MVM, path, &cmd.hdr);
	if (IS_ERR(mvm))
		return mvm;

	ret = q6mvm_set_dual_control(mvm);
	if (ret) {
		dev_err(mvm->dev, "failed to set dual control: %d\n", ret);
		q6voice_session_release(mvm);
		return ERR_PTR(ret);
	}

	return mvm;
}
EXPORT_SYMBOL_GPL(q6mvm_session_create);

int q6mvm_attach(struct q6voice_session *mvm, struct q6voice_session *cvp,
		 bool state)
{
	struct vss_imvm_cmd_attach_vocproc_cmd cmd;

	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = state ? VSS_IMVM_CMD_ATTACH_VOCPROC : VSS_IMVM_CMD_DETACH_VOCPROC;

	cmd.handle = cvp->handle;

	return q6voice_common_send(mvm, &cmd.hdr);
}
EXPORT_SYMBOL_GPL(q6mvm_attach);

int q6mvm_start(struct q6voice_session *mvm, bool state)
{
	struct apr_pkt cmd;

	cmd.hdr.pkt_size = APR_HDR_SIZE;
	cmd.hdr.opcode = state ? VSS_IMVM_CMD_START_VOICE : VSS_IMVM_CMD_STOP_VOICE;

	return q6voice_common_send(mvm, &cmd.hdr);
}
EXPORT_SYMBOL_GPL(q6mvm_start);

static int q6mvm_probe(struct apr_device *adev)
{
	int ret;

	ret = q6voice_common_probe(adev, Q6VOICE_SERVICE_MVM);
	if (ret)
		return ret;

	return of_platform_populate(adev->dev.of_node, NULL, NULL, &adev->dev);
}

static void q6mvm_remove(struct apr_device *adev)
{
	of_platform_depopulate(&adev->dev);
	q6voice_common_remove(adev);
}

static const struct of_device_id q6mvm_device_id[]  = {
	{ .compatible = "qcom,q6mvm" },
	{},
};
MODULE_DEVICE_TABLE(of, q6mvm_device_id);

static struct apr_driver qcom_q6mvm_driver = {
	.probe = q6mvm_probe,
	.remove = q6mvm_remove,
	.callback = q6voice_common_callback,
	.driver = {
		.name = "qcom-q6mvm",
		.of_match_table = of_match_ptr(q6mvm_device_id),
	},
};

module_apr_driver(qcom_q6mvm_driver);
MODULE_DESCRIPTION("Q6 Multimode Voice Manager");
MODULE_LICENSE("GPL");
