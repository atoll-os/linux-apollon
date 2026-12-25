// SPDX-License-Identifier: GPL-2.0
/*
 * Vocoder packet mailbox shared by the ADSP and an external PCIe modem
 * (SDX55M), mapped for both and handed to MVM. Based on downstream voice_mhi.
 */

#include <linux/device/bus.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/mhi.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include "q6mvm.h"

struct q6voice_mailbox {
	struct device *pcie_dev;
	phys_addr_t phys;
	size_t size;
	dma_addr_t adsp;
	dma_addr_t pcie;
};

static int q6voice_mailbox_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct q6voice_mailbox *mb;
	struct of_phandle_args args;
	u64 sid = 0;
	struct device_node *np;
	struct reserved_mem *rmem;
	void *va;

	mb = devm_kzalloc(dev, sizeof(*mb), GFP_KERNEL);
	if (!mb)
		return -ENOMEM;

	np = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!np)
		return dev_err_probe(dev, -EINVAL, "no memory-region\n");
	rmem = of_reserved_mem_lookup(np);
	of_node_put(np);
	if (!rmem)
		return dev_err_probe(dev, -EINVAL, "memory-region not reserved\n");
	mb->phys = rmem->base;
	mb->size = rmem->size;

	np = of_parse_phandle(dev->of_node, "qcom,pcie-device", 0);
	if (!np)
		return dev_err_probe(dev, -EINVAL, "no qcom,pcie-device\n");
	mb->pcie_dev = bus_find_device_by_of_node(&pci_bus_type, np);
	of_node_put(np);
	if (!mb->pcie_dev)
		return dev_err_probe(dev, -EPROBE_DEFER, "PCIe device not present\n");

	va = memremap(mb->phys, mb->size, MEMREMAP_WC);
	if (!va) {
		put_device(mb->pcie_dev);
		return -ENOMEM;
	}
	memset(va, 0, mb->size);
	memunmap(va);

	/* the ADSP expects the SMMU SID in the upper address bits, as q6asm-dai */
	if (!of_parse_phandle_with_args(dev->of_node, "iommus", "#iommu-cells", 0, &args)) {
		sid = (u64)(args.args[0] & 0xf) << 32;
		of_node_put(args.np);
	}

	mb->adsp = dma_map_resource(dev, mb->phys, mb->size, DMA_BIDIRECTIONAL, 0);
	if (dma_mapping_error(dev, mb->adsp)) {
		put_device(mb->pcie_dev);
		return dev_err_probe(dev, -ENOMEM, "ADSP mapping failed\n");
	}

	mb->pcie = dma_map_resource(mb->pcie_dev, mb->phys, mb->size,
				    DMA_BIDIRECTIONAL, 0);
	if (dma_mapping_error(mb->pcie_dev, mb->pcie)) {
		dma_unmap_resource(dev, mb->adsp, mb->size, DMA_BIDIRECTIONAL, 0);
		put_device(mb->pcie_dev);
		return dev_err_probe(dev, -ENOMEM, "PCIe mapping failed\n");
	}

	platform_set_drvdata(pdev, mb);
	q6mvm_set_mailbox(mb->adsp | sid, mb->pcie, mb->size);

	dev_info(dev, "mailbox %pa (%zu bytes): adsp %pad sid %#llx, pcie %pad\n",
		 &mb->phys, mb->size, &mb->adsp, sid >> 32, &mb->pcie);

	return 0;
}

static void q6voice_mailbox_remove(struct platform_device *pdev)
{
	struct q6voice_mailbox *mb = platform_get_drvdata(pdev);

	q6mvm_set_mailbox(0, 0, 0);
	dma_unmap_resource(mb->pcie_dev, mb->pcie, mb->size, DMA_BIDIRECTIONAL, 0);
	dma_unmap_resource(&pdev->dev, mb->adsp, mb->size, DMA_BIDIRECTIONAL, 0);
	put_device(mb->pcie_dev);
}

static struct mhi_device *q6voice_mhi;

/* device wake vote during calls, as the vendor voice_mhi */
static int q6voice_mhi_wake(bool on)
{
	if (!on) {
		mhi_device_put(q6voice_mhi);
		return 0;
	}

	return mhi_device_get_sync(q6voice_mhi);
}

static int q6voice_mhi_probe(struct mhi_device *mhi_dev,
			     const struct mhi_device_id *id)
{
	q6voice_mhi = mhi_dev;
	q6mvm_set_wake(q6voice_mhi_wake);

	/* the modem (re)started: tell the ADSP where the mailbox is again */
	if (q6mvm_send_mailbox_config())
		dev_warn(&mhi_dev->dev, "mailbox memory config failed\n");

	return 0;
}

static void q6voice_mhi_remove(struct mhi_device *mhi_dev)
{
	q6mvm_set_wake(NULL);
	q6voice_mhi = NULL;
}

static const struct mhi_device_id q6voice_mhi_match[] = {
	{ .chan = "AUDIO_VOICE_0" },
	{}
};
MODULE_DEVICE_TABLE(mhi, q6voice_mhi_match);

static struct mhi_driver q6voice_mhi_driver = {
	.id_table = q6voice_mhi_match,
	.probe = q6voice_mhi_probe,
	.remove = q6voice_mhi_remove,
	.driver.name = "q6voice-mhi",
};

static const struct of_device_id q6voice_mailbox_of_match[] = {
	{ .compatible = "qcom,q6voice-mailbox" },
	{}
};
MODULE_DEVICE_TABLE(of, q6voice_mailbox_of_match);

static struct platform_driver q6voice_mailbox_driver = {
	.probe = q6voice_mailbox_probe,
	.remove = q6voice_mailbox_remove,
	.driver = {
		.name = "q6voice-mailbox",
		.of_match_table = q6voice_mailbox_of_match,
	},
};

static int __init q6voice_mailbox_init(void)
{
	int ret = mhi_driver_register(&q6voice_mhi_driver);

	if (ret)
		return ret;
	ret = platform_driver_register(&q6voice_mailbox_driver);
	if (ret)
		mhi_driver_unregister(&q6voice_mhi_driver);

	return ret;
}
module_init(q6voice_mailbox_init);

static void __exit q6voice_mailbox_exit(void)
{
	platform_driver_unregister(&q6voice_mailbox_driver);
	mhi_driver_unregister(&q6voice_mhi_driver);
}
module_exit(q6voice_mailbox_exit);

MODULE_DESCRIPTION("Q6Voice mailbox for external PCIe modems");
MODULE_LICENSE("GPL");
