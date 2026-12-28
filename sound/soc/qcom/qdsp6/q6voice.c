// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2012-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2020, Stephan Gerhold

#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include "q6afe.h"
#include "q6cvp.h"
#include "q6cvs.h"
#include "q6mvm.h"
#include "q6voice-common.h"

#define VSS_IVOCPROC_TOPOLOGY_ID_NONE			0x00010F70
#define VSS_IVOCPROC_TOPOLOGY_ID_RX_DEFAULT		0x00010F77

/* the vendor HAL's default in-call volume index, sent as the step */
#define Q6VOICE_RX_VOL_STEP				5
/*
 * The volume steps are in the calibration per network (GSM, LTE, ...), and the DSP
 * refuses a step until the modem has said which network the call is on: ask again.
 */
#define Q6VOICE_RX_VOL_RETRY_MS				500
#define Q6VOICE_RX_VOL_TRIES				20

#define VSS_IMEMORY_CMD_MAP_PHYSICAL			0x00011334
#define VSS_IMEMORY_CMD_UNMAP				0x00011337

/*
 * Calibration recipe (firmware "<qcom,calibration-prefix>-<set>.q6vr"), built in userspace
 * from the vendor ACDB: create the CVP session, send its in-band parameters, then map and
 * register each calibration buffer.
 */
#define Q6VR_MAGIC					0x52563651
#define Q6VOICE_MAX_CAL					8

enum q6vr_type {
	Q6VR_CREATE = 1,
	Q6VR_SEND,
	Q6VR_CAL,
};

struct q6vr_header {
	__le32 magic;
	__le32 version;
	__le32 count;
} __packed;

struct q6vr_record {
	__le32 type;
	__le32 service;
	__le32 opcode;
	__le32 dereg_opcode;
	__le32 tail_len;
	__le32 data_len;
} __packed;

struct vss_imemory_table {
	__le32 next_lsw, next_msw, next_size;
	__le64 block_address;
	__le32 block_size;
} __packed;

struct vss_imemory_cmd_map_physical {
	struct apr_hdr hdr;
	u32 table_lsw;
	u32 table_msw;
	u32 table_size;
	u8 is_cached;
	u16 cache_line_size;
	u32 access_mask;
	u32 page_align;
	u8 min_data_width;
	u8 max_data_width;
} __packed;

struct q6voice_cal_buf {
	enum q6voice_service_type service;
	u32 dereg_opcode;
	u32 handle;
	bool registered;
	void *va;
	dma_addr_t iova;
	size_t size;
};

static const char *const q6voice_cal_sets[] = { "none", "handset", "speaker" };

struct q6voice_path_runtime {
	struct q6voice_session *sessions[Q6VOICE_SERVICE_COUNT];
	unsigned int started;
	bool recording, playing;
	struct q6voice_cal_buf cal[Q6VOICE_MAX_CAL];
	unsigned int ncal;
};

struct q6voice_path {
	struct q6voice *v;

	/* the modem's name for the sessions, not always this path's own */
	enum q6voice_path_type type;
	int tx_port, rx_port;
	u32 tx_topo, rx_topo;
	bool tx_mute;
	bool record, music;
	unsigned int cal_set;
	/* Serialize access to voice path session */
	struct mutex lock;
	struct q6voice_path_runtime *runtime;
	struct delayed_work vol_work;
	unsigned int vol_tries;
};

struct q6voice {
	struct device *dev;
	bool cvd_v2_3;
	const char *cal_prefix;
	/* the ADSP takes its SMMU stream id in the upper address bits */
	u64 sid;
	/* memory map table, one entry, rewritten for every map */
	struct vss_imemory_table *table;
	dma_addr_t table_iova;
	struct q6voice_path paths[Q6VOICE_PATH_COUNT];
};

static inline struct q6voice_session *session_create(enum q6voice_path_type type,
						     int tx_port, int rx_port,
						     u32 tx_topo, u32 rx_topo)
{
	return q6cvp_session_create(type, tx_port, rx_port, tx_topo, rx_topo);
}

static struct q6voice_session *session_create_v3(enum q6voice_path_type type,
						 int tx_port, int rx_port,
						 u32 tx_topo, u32 rx_topo)
{
	struct q6voice_session *cvp;

	cvp = q6cvp_session_create_v3(type, tx_port, rx_port, tx_topo, rx_topo);
	if (cvp == NULL)
		return NULL;

	q6cvp_send_channel_info(cvp, false);
	q6cvp_send_channel_info(cvp, true);

	q6cvp_send_media_format(cvp, rx_port, false);
	q6cvp_send_media_format(cvp, tx_port, true);

	q6cvp_topology_commit(cvp);

	return cvp;
}

static int q6voice_cal_map(struct q6voice *v, struct q6voice_session *mvm,
			   struct q6voice_cal_buf *c)
{
	struct vss_imemory_cmd_map_physical cmd = {};
	dma_addr_t table = v->table_iova | v->sid;
	int ret;

	memset(v->table, 0, sizeof(*v->table));
	v->table->block_address = cpu_to_le64(c->iova | v->sid);
	v->table->block_size = cpu_to_le32(c->size);

	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = VSS_IMEMORY_CMD_MAP_PHYSICAL;
	cmd.table_lsw = lower_32_bits(table);
	cmd.table_msw = upper_32_bits(table);
	cmd.table_size = sizeof(*v->table);
	/* as the vendor driver: cached, 128 byte lines, read/write, 4 KiB pages */
	cmd.is_cached = 1;
	cmd.cache_line_size = 128;
	cmd.access_mask = 3;
	cmd.page_align = SZ_4K;
	cmd.min_data_width = 8;
	cmd.max_data_width = 64;

	ret = q6voice_common_send(mvm, &cmd.hdr);
	if (!ret)
		c->handle = mvm->rsp;

	return ret;
}

static void q6voice_cal_teardown(struct q6voice_path *p)
{
	struct q6voice_path_runtime *rt = p->runtime;
	struct q6voice_session *mvm = rt->sessions[Q6VOICE_SERVICE_MVM];
	struct device *dev = p->v->dev;
	unsigned int i;

	for (i = rt->ncal; i-- > 0;) {
		struct q6voice_cal_buf *c = &rt->cal[i];

		if (c->registered && rt->sessions[c->service])
			q6voice_common_send_raw(rt->sessions[c->service],
						c->dereg_opcode, NULL, 0);
	}

	for (i = 0; i < rt->ncal; i++) {
		struct q6voice_cal_buf *c = &rt->cal[i];

		if (c->handle && mvm)
			q6voice_common_send_raw(mvm, VSS_IMEMORY_CMD_UNMAP,
						&c->handle, sizeof(c->handle));
		dma_free_coherent(dev, c->size, c->va, c->iova);
	}
	memset(rt->cal, 0, sizeof(rt->cal));
	rt->ncal = 0;
}

static int q6voice_cal_register(struct q6voice_path *p, const struct q6vr_record *r,
				const u8 *tail, const u8 *data)
{
	struct q6voice_path_runtime *rt = p->runtime;
	struct q6voice *v = p->v;
	u32 service = le32_to_cpu(r->service);
	u32 tail_len = le32_to_cpu(r->tail_len);
	u32 data_len = le32_to_cpu(r->data_len);
	struct q6voice_cal_buf *c;
	dma_addr_t addr;
	u32 *payload;
	int ret;

	if (rt->ncal == Q6VOICE_MAX_CAL || !rt->sessions[service])
		return -EINVAL;

	c = &rt->cal[rt->ncal];
	c->service = service;
	c->dereg_opcode = le32_to_cpu(r->dereg_opcode);
	c->size = PAGE_ALIGN(data_len);
	c->va = dma_alloc_coherent(v->dev, c->size, &c->iova, GFP_KERNEL);
	if (!c->va)
		return -ENOMEM;
	memcpy(c->va, data, data_len);
	rt->ncal++;

	ret = q6voice_cal_map(v, rt->sessions[Q6VOICE_SERVICE_MVM], c);
	if (ret)
		return ret;

	/* {handle, address, size} then the column table */
	payload = kzalloc(4 * sizeof(u32) + tail_len, GFP_KERNEL);
	if (!payload)
		return -ENOMEM;
	addr = c->iova | v->sid;
	payload[0] = c->handle;
	payload[1] = lower_32_bits(addr);
	payload[2] = upper_32_bits(addr);
	payload[3] = data_len;
	memcpy(&payload[4], tail, tail_len);

	ret = q6voice_common_send_raw(rt->sessions[service], le32_to_cpu(r->opcode),
				      payload, 4 * sizeof(u32) + tail_len);
	kfree(payload);
	if (!ret)
		c->registered = true;

	return ret;
}

/* Replay the recipe of the selected calibration set; creates the CVP session. */
static int q6voice_cal_setup(struct q6voice_path *p)
{
	struct q6voice_path_runtime *rt = p->runtime;
	struct q6voice *v = p->v;
	const struct q6vr_header *h;
	const struct firmware *fw;
	char name[128];
	size_t off;
	u32 i, count;
	int ret;

	snprintf(name, sizeof(name), "%s-%s.q6vr", v->cal_prefix,
		 q6voice_cal_sets[p->cal_set]);
	ret = request_firmware(&fw, name, v->dev);
	if (ret)
		return ret;

	ret = -EINVAL;
	if (fw->size < sizeof(*h))
		goto out;
	h = (const struct q6vr_header *)fw->data;
	if (le32_to_cpu(h->magic) != Q6VR_MAGIC || le32_to_cpu(h->version) != 1)
		goto out;
	count = le32_to_cpu(h->count);
	off = sizeof(*h);

	for (i = 0; i < count; i++) {
		const struct q6vr_record *r = (const void *)(fw->data + off);
		u32 service, opcode, tail_len, data_len;
		const u8 *tail, *data;
		struct q6voice_session *s;

		if (off + sizeof(*r) > fw->size)
			goto bad;
		service = le32_to_cpu(r->service);
		opcode = le32_to_cpu(r->opcode);
		tail_len = le32_to_cpu(r->tail_len);
		data_len = le32_to_cpu(r->data_len);
		tail = fw->data + off + sizeof(*r);
		data = tail + ALIGN(tail_len, 4);
		off += sizeof(*r) + ALIGN(tail_len, 4) + ALIGN(data_len, 4);
		if (off > fw->size || service >= Q6VOICE_SERVICE_COUNT)
			goto bad;

		switch (le32_to_cpu(r->type)) {
		case Q6VR_CREATE:
			s = q6voice_session_create_raw(service, p->type, opcode,
						       tail, tail_len);
			if (IS_ERR(s)) {
				ret = PTR_ERR(s);
				goto out;
			}
			rt->sessions[service] = s;
			ret = 0;
			break;
		case Q6VR_SEND:
			if (!rt->sessions[service])
				goto bad;
			ret = q6voice_common_send_raw(rt->sessions[service], opcode,
						      tail, tail_len);
			break;
		case Q6VR_CAL:
			ret = q6voice_cal_register(p, r, tail, data);
			break;
		default:
			goto bad;
		}
		if (ret) {
			dev_err(v->dev, "%s: record %u (%#x) failed: %d\n", name, i,
				opcode, ret);
			goto out;
		}
	}
	dev_info(v->dev, "%s: %u calibration buffers\n", name, rt->ncal);
	ret = 0;
	goto out;
bad:
	dev_err(v->dev, "%s: malformed at record %u\n", name, i);
	ret = -EINVAL;
out:
	release_firmware(fw);
	return ret;
}

static void q6voice_vol_work(struct work_struct *work)
{
	struct q6voice_path *p = container_of(to_delayed_work(work), struct q6voice_path,
					      vol_work);
	struct device *dev = p->v->dev;
	struct q6voice_session *cvp;
	int ret;

	mutex_lock(&p->lock);
	if (!p->runtime || p->runtime->started != 3)
		goto out;
	cvp = p->runtime->sessions[Q6VOICE_SERVICE_CVP];
	if (!cvp)
		goto out;

	ret = q6cvp_set_rx_vol_step(cvp, Q6VOICE_RX_VOL_STEP);
	p->vol_tries++;
	if (!ret)
		dev_info(dev, "rx volume set at try %u\n", p->vol_tries);
	else if (p->vol_tries < Q6VOICE_RX_VOL_TRIES)
		schedule_delayed_work(&p->vol_work,
				      msecs_to_jiffies(Q6VOICE_RX_VOL_RETRY_MS));
	else
		dev_warn(dev, "failed to set rx volume: %d\n", ret);
out:
	mutex_unlock(&p->lock);
}

static int q6voice_path_incall(struct q6voice_path *p, bool record, bool music)
{
	struct q6voice_path_runtime *r = p->runtime;
	struct q6voice_session *cvs = r->sessions[Q6VOICE_SERVICE_CVS];
	int ret = 0, err;

	if (r->recording != record) {
		ret = q6cvs_record(cvs, record);
		if (ret)
			dev_warn(p->v->dev, "failed to %s in-call record: %d\n",
				 record ? "start" : "stop", ret);
		else
			r->recording = record;
	}
	if (r->playing != music) {
		err = q6cvs_playback(cvs, music);
		if (err)
			dev_warn(p->v->dev, "failed to %s in-call music: %d\n",
				 music ? "start" : "stop", err);
		else
			r->playing = music;
		ret = ret ?: err;
	}

	return ret;
}

/* the DSP's own mute leaves the music in: a muted call gets none */
static int q6voice_path_incall_sync(struct q6voice_path *p)
{
	return q6voice_path_incall(p, p->record, p->music && !p->tx_mute);
}

static int q6voice_path_start(struct q6voice_path *p)
{
	struct device *dev = p->v->dev;
	struct q6voice_session *mvm, *cvp, *cvs;
	int ret;

	dev_dbg(dev, "start path %d\n", p->type);

	mvm = p->runtime->sessions[Q6VOICE_SERVICE_MVM];
	if (!mvm) {
		mvm = q6mvm_session_create(p->type);
		if (IS_ERR(mvm))
			return PTR_ERR(mvm);
		p->runtime->sessions[Q6VOICE_SERVICE_MVM] = mvm;
	}

	cvs = p->runtime->sessions[Q6VOICE_SERVICE_CVS];
	if (!cvs) {
		cvs = q6cvs_session_create(p->type);
		if (IS_ERR(cvs))
			return PTR_ERR(cvs);
		p->runtime->sessions[Q6VOICE_SERVICE_CVS] = cvs;
	}

	cvp = p->runtime->sessions[Q6VOICE_SERVICE_CVP];
	if (!cvp && p->cal_set && p->v->cal_prefix) {
		ret = q6voice_cal_setup(p);
		if (ret) {
			dev_warn(dev, "calibration failed (%d), running without\n", ret);
			q6voice_cal_teardown(p);
			if (p->runtime->sessions[Q6VOICE_SERVICE_CVP]) {
				q6voice_session_release(p->runtime->sessions[Q6VOICE_SERVICE_CVP]);
				p->runtime->sessions[Q6VOICE_SERVICE_CVP] = NULL;
			}
		}
		cvp = p->runtime->sessions[Q6VOICE_SERVICE_CVP];
	}
	if (!cvp) {
		if (p->v->cvd_v2_3)
			cvp = session_create_v3(p->type,
						q6afe_get_port_id(p->tx_port),
						q6afe_get_port_id(p->rx_port),
						p->tx_topo, p->rx_topo);
		else
			cvp = session_create(p->type,
					     q6afe_get_port_id(p->tx_port),
					     q6afe_get_port_id(p->rx_port),
					     p->tx_topo, p->rx_topo);

		if (IS_ERR(cvp))
			return PTR_ERR(cvp);
		p->runtime->sessions[Q6VOICE_SERVICE_CVP] = cvp;
	}

	ret = q6cvp_enable(cvp, true);
	if (ret) {
		dev_err(dev, "failed to enable cvp: %d\n", ret);
		goto cvp_err;
	}

	ret = q6mvm_attach(mvm, cvp, true);
	if (ret) {
		dev_err(dev, "failed to attach cvp to mvm: %d\n", ret);
		goto attach_err;
	}

	ret = q6cvs_set_mute(cvs, true, p->tx_mute);
	if (ret)
		dev_warn(dev, "failed to set tx mute: %d\n", ret);

	ret = q6mvm_start(mvm, true);
	if (ret) {
		dev_err(dev, "failed to start voice: %d\n", ret);
		goto start_err;
	}

	/* the call goes on without them */
	q6voice_path_incall_sync(p);

	p->vol_tries = 0;
	mod_delayed_work(system_percpu_wq, &p->vol_work, 0);

	return ret;

start_err:
	q6mvm_start(mvm, false);
attach_err:
	q6mvm_attach(mvm, cvp, false);
cvp_err:
	q6cvp_enable(cvp, false);
	return ret;
}

int q6voice_start(struct q6voice *v, enum q6voice_path_type path, bool capture)
{
	struct q6voice_path *p = &v->paths[path];
	int ret = 0;

	mutex_lock(&p->lock);
	if (!p->runtime) {
		p->runtime = kzalloc_obj(*p->runtime, GFP_KERNEL);
		if (!p->runtime) {
			ret = -ENOMEM;
			goto out;
		}
	}

	if (p->runtime->started & BIT(capture)) {
		ret = -EALREADY;
		goto out;
	}

	p->runtime->started |= BIT(capture);

	/* FIXME: For now we only start if both RX/TX are active */
	if (p->runtime->started != 3)
		goto out;

	ret = q6mvm_wake(true);
	if (ret) {
		p->runtime->started &= ~BIT(capture);
		dev_err(v->dev, "failed to wake the modem: %d\n", ret);
		goto out;
	}

	ret = q6voice_path_start(p);
	if (ret) {
		q6mvm_wake(false);
		p->runtime->started &= ~BIT(capture);
		dev_err(v->dev, "failed to start path %d: %d\n", path, ret);
		goto out;
	}

out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_start);

static void q6voice_path_stop(struct q6voice_path *p)
{
	struct device *dev = p->v->dev;
	struct q6voice_session *mvm = p->runtime->sessions[Q6VOICE_SERVICE_MVM];
	struct q6voice_session *cvp = p->runtime->sessions[Q6VOICE_SERVICE_CVP];
	int ret;

	dev_dbg(dev, "stop path %d\n", p->type);

	/* not _sync: it takes the lock held here, and then finds the path stopped */
	cancel_delayed_work(&p->vol_work);

	q6voice_path_incall(p, false, false);

	ret = q6mvm_start(mvm, false);
	if (ret)
		dev_err(dev, "failed to stop voice: %d\n", ret);

	/* none after a failed calibration switch */
	if (cvp) {
		ret = q6mvm_attach(mvm, cvp, false);
		if (ret)
			dev_err(dev, "failed to detach cvp from mvm: %d\n", ret);

		ret = q6cvp_enable(cvp, false);
		if (ret)
			dev_err(dev, "failed to disable cvp: %d\n", ret);
	}

	q6voice_cal_teardown(p);
}

static void q6voice_path_release(struct q6voice_path *p)
{
	struct q6voice_path_runtime *runtime = p->runtime;
	enum q6voice_service_type svc;

	if (runtime->ncal)
		q6voice_cal_teardown(p);

	for (svc = 0; svc < Q6VOICE_SERVICE_COUNT; ++svc) {
		if (runtime->sessions[svc])
			q6voice_session_release(runtime->sessions[svc]);
		runtime->sessions[svc] = NULL;
	}
}

static void q6voice_path_destroy(struct q6voice_path *p)
{
	struct q6voice_path_runtime *runtime = p->runtime;

	q6voice_path_release(p);

	p->runtime = NULL;
	kfree(runtime);
}

int q6voice_stop(struct q6voice *v, enum q6voice_path_type path, bool capture)
{
	struct q6voice_path *p = &v->paths[path];
	int ret = 0;

	mutex_lock(&p->lock);
	if (!p->runtime || !(p->runtime->started & BIT(capture)))
		goto out;

	if (p->runtime->started == 3) {
		q6voice_path_stop(p);
		q6mvm_wake(false);
	}

	p->runtime->started &= ~BIT(capture);

	if (p->runtime->started == 0)
		q6voice_path_destroy(p);

out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_stop);

static void q6voice_free(void *data)
{
	struct q6voice *v = data;
	enum q6voice_path_type path;

	for (path = 0; path < Q6VOICE_PATH_COUNT; ++path) {
		struct q6voice_path *p = &v->paths[path];

		mutex_lock(&p->lock);
		if (p->runtime) {
			dev_warn(v->dev,
				 "q6voice_remove() called while path %d is active\n",
				 path);

			if (p->runtime->started == 3)
				q6voice_path_stop(p);
			q6voice_path_destroy(p);
		}
		mutex_unlock(&p->lock);
		cancel_delayed_work_sync(&p->vol_work);
		mutex_destroy(&p->lock);
	}
}

struct q6voice *q6voice_create(struct device *dev, bool cvd_v2_3)
{
	struct q6voice *v;
	enum q6voice_path_type path;
	int ret;

	v = devm_kzalloc(dev, sizeof(*v), GFP_KERNEL);
	if (!v)
		return ERR_PTR(-ENOMEM);

	v->dev = dev;
	v->cvd_v2_3 = cvd_v2_3;

	if (!of_property_read_string(dev->of_node, "qcom,calibration-prefix",
				     &v->cal_prefix)) {
		struct of_phandle_args args;

		if (!of_parse_phandle_with_args(dev->of_node, "iommus", "#iommu-cells",
						0, &args)) {
			v->sid = (u64)(args.args[0] & 0xf) << 32;
			of_node_put(args.np);
		}
		/*
		 * the voice memory mapper only takes the vendor audio IOVA pool
		 * (0x10000000-0x1fffffff); top-down allocation below 512 MiB lands there
		 */
		if (dma_set_mask_and_coherent(dev, DMA_BIT_MASK(29)))
			return ERR_PTR(-EIO);
		v->table = dmam_alloc_coherent(dev, SZ_4K, &v->table_iova, GFP_KERNEL);
		if (!v->table)
			return ERR_PTR(-ENOMEM);
	}

	for (path = 0; path < Q6VOICE_PATH_COUNT; ++path) {
		struct q6voice_path *p = &v->paths[path];

		p->v = v;
		p->type = path;
		/* SM_ECNS without ACDB calibration emits no uplink packets */
		p->tx_topo = VSS_IVOCPROC_TOPOLOGY_ID_NONE;
		p->rx_topo = VSS_IVOCPROC_TOPOLOGY_ID_RX_DEFAULT;
		mutex_init(&p->lock);
		INIT_DELAYED_WORK(&p->vol_work, q6voice_vol_work);
	}

	ret = devm_add_action(dev, q6voice_free, v);
	if (ret)
		return ERR_PTR(ret);

	return v;
}
EXPORT_SYMBOL_GPL(q6voice_create);

int q6voice_get_port(struct q6voice *v, enum q6voice_path_type path,
		     bool capture)
{
	struct q6voice_path *p = &v->paths[path];

	if (capture)
		return p->tx_port;
	else
		return p->rx_port;
}
EXPORT_SYMBOL_GPL(q6voice_get_port);

void q6voice_set_port(struct q6voice *v, enum q6voice_path_type path,
		      bool capture, int index)
{
	struct q6voice_path *p = &v->paths[path];

	if (capture)
		p->tx_port = index;
	else
		p->rx_port = index;
}
EXPORT_SYMBOL_GPL(q6voice_set_port);

u32 q6voice_get_topology(struct q6voice *v, enum q6voice_path_type path,
			 bool capture)
{
	struct q6voice_path *p = &v->paths[path];

	if (capture)
		return p->tx_topo;
	else
		return p->rx_topo;
}
EXPORT_SYMBOL_GPL(q6voice_get_topology);

void q6voice_set_topology(struct q6voice *v, enum q6voice_path_type path,
			  bool capture, u32 topo)
{
	struct q6voice_path *p = &v->paths[path];

	if (capture)
		p->tx_topo = topo;
	else
		p->rx_topo = topo;
}
EXPORT_SYMBOL_GPL(q6voice_set_topology);

unsigned int q6voice_get_cal_set(struct q6voice *v, enum q6voice_path_type path)
{
	return v->paths[path].cal_set;
}
EXPORT_SYMBOL_GPL(q6voice_get_cal_set);

int q6voice_set_cal_set(struct q6voice *v, enum q6voice_path_type path, unsigned int set)
{
	struct q6voice_path *p = &v->paths[path];
	int ret = 0;

	if (set >= ARRAY_SIZE(q6voice_cal_sets))
		return -EINVAL;

	mutex_lock(&p->lock);
	if (set == p->cal_set)
		goto out;
	p->cal_set = set;

	/* in a call: recreate the CVP session with the new calibration */
	if (p->runtime && p->runtime->started == 3) {
		q6voice_path_stop(p);
		if (p->runtime->sessions[Q6VOICE_SERVICE_CVP])
			q6voice_session_release(p->runtime->sessions[Q6VOICE_SERVICE_CVP]);
		p->runtime->sessions[Q6VOICE_SERVICE_CVP] = NULL;
		ret = q6voice_path_start(p);
		if (ret)
			dev_err(v->dev, "failed to restart path %d: %d\n", path, ret);
	}
out:
	mutex_unlock(&p->lock);

	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_set_cal_set);

bool q6voice_get_tx_mute(struct q6voice *v, enum q6voice_path_type path)
{
	return v->paths[path].tx_mute;
}
EXPORT_SYMBOL_GPL(q6voice_get_tx_mute);

int q6voice_set_tx_mute(struct q6voice *v, enum q6voice_path_type path, bool mute)
{
	struct q6voice_path *p = &v->paths[path];
	int ret = 0;

	mutex_lock(&p->lock);
	p->tx_mute = mute;
	if (p->runtime && p->runtime->started == 3) {
		int err = q6voice_path_incall_sync(p);

		ret = q6cvs_set_mute(p->runtime->sessions[Q6VOICE_SERVICE_CVS],
				     true, mute) ?: err;
	}
	mutex_unlock(&p->lock);

	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_set_tx_mute);

bool q6voice_get_second_line(struct q6voice *v)
{
	return v->paths[Q6VOICE_PATH_VOICEMMODE1].type == Q6VOICE_PATH_VOICEMMODE2;
}
EXPORT_SYMBOL_GPL(q6voice_get_second_line);

int q6voice_set_second_line(struct q6voice *v, bool second)
{
	struct q6voice_path *p = &v->paths[Q6VOICE_PATH_VOICEMMODE1];
	enum q6voice_path_type type = second ? Q6VOICE_PATH_VOICEMMODE2 :
					       Q6VOICE_PATH_VOICEMMODE1;
	bool running;
	int ret = 0;

	mutex_lock(&p->lock);
	if (p->type == type)
		goto out;

	/* the sound may have started before anyone knew whose call it is */
	running = p->runtime && p->runtime->started == 3;
	if (running)
		q6voice_path_stop(p);
	if (p->runtime)
		q6voice_path_release(p);

	p->type = type;

	if (running) {
		ret = q6voice_path_start(p);
		if (ret) {
			dev_err(v->dev, "failed to change the line: %d\n", ret);
			q6voice_path_release(p);
			q6mvm_wake(false);
			p->runtime->started = 0;
		}
	}
out:
	mutex_unlock(&p->lock);

	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_set_second_line);

bool q6voice_get_incall(struct q6voice *v, enum q6voice_path_type path, bool music)
{
	struct q6voice_path *p = &v->paths[path];

	return music ? p->music : p->record;
}
EXPORT_SYMBOL_GPL(q6voice_get_incall);

int q6voice_set_incall(struct q6voice *v, enum q6voice_path_type path, bool music, bool on)
{
	struct q6voice_path *p = &v->paths[path];
	bool *want = music ? &p->music : &p->record;
	int ret = 0;

	mutex_lock(&p->lock);
	*want = on;
	if (p->runtime && p->runtime->started == 3)
		ret = q6voice_path_incall_sync(p);
	/* refused: off, as user space will take it */
	if (ret && on)
		*want = false;
	mutex_unlock(&p->lock);

	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_set_incall);

MODULE_AUTHOR("Stephan Gerhold <stephan@gerhold.net>");
MODULE_DESCRIPTION("Q6Voice driver");
MODULE_LICENSE("GPL");
