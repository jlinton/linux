// SPDX-License-Identifier: GPL-2.0-only
/* Virtio-msg AMP with ACPI extended PCC doorbells. */

#include <linux/acpi.h>
#include <linux/delay.h>
#include <linux/dma-map-ops.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <acpi/pcc.h>

#include "virtio_msg_amp.h"

struct vmsg_pcc {
	struct virtio_msg_amp amp;
	struct mbox_client tx_client;
	struct mbox_client rx_client;
	struct pcc_mbox_chan *tx;
	struct pcc_mbox_chan *rx;
	struct work_struct notify;
	struct delayed_work poll;
	bool ready;
	bool failed;
};

/* Coalesce kicks while a previous PCC command is outstanding. */
static void vmsg_pcc_notify(struct work_struct *work)
{
	struct vmsg_pcc *bus = container_of(work, struct vmsg_pcc, notify);
	struct acpi_pcct_ext_pcc_shared_memory __iomem *hdr = bus->tx->shmem;
	int ret;

	if (bus->failed)
		return;

	iowrite32(PCC_CMD_COMPLETION_NOTIFY, &hdr->flags);
	iowrite32(sizeof(hdr->command), &hdr->length);
	iowrite32(0, &hdr->command);
	ret = mbox_send_message(bus->tx->mchan, bus);
	if (ret < 0) {
		bus->failed = true;
		dev_err(bus->amp.dev, "PCC notification failed: %d\n", ret);
		return;
	}

	if (bus->tx->min_turnaround_time)
		fsleep(bus->tx->min_turnaround_time);
}

static void vmsg_pcc_poll(struct work_struct *work)
{
	struct vmsg_pcc *bus = container_of(to_delayed_work(work), struct vmsg_pcc, poll);

	virtio_msg_amp_event(&bus->amp);
	schedule_delayed_work(&bus->poll, msecs_to_jiffies(5));
}

static void vmsg_pcc_stop_rx(struct vmsg_pcc *bus)
{
	if (bus->rx)
		pcc_mbox_free_channel(bus->rx);
	else
		disable_delayed_work_sync(&bus->poll);
}

static void vmsg_pcc_kick(struct virtio_msg_amp *amp)
{
	struct vmsg_pcc *bus = container_of(amp, struct vmsg_pcc, amp);

	/* The first outgoing message establishes that both queues are ready. */
	smp_store_release(&bus->ready, true);
	schedule_work(&bus->notify);
	if (!bus->rx)
		schedule_delayed_work(&bus->poll, 0);
}

static void vmsg_pcc_receive(struct mbox_client *client, void *data)
{
	struct vmsg_pcc *bus = container_of(client, struct vmsg_pcc, rx_client);

	/* Pair with the first kick before reading the AMP queues. */
	if (smp_load_acquire(&bus->ready))
		virtio_msg_amp_event(&bus->amp);
}

static struct virtio_msg_amp_ops vmsg_pcc_ops = {
	.tx_notify = vmsg_pcc_kick,
};

/* The mailbox API does not expose the subspace type to clients. */
static int vmsg_pcc_check_channels(u32 tx, u32 rx)
{
	struct acpi_table_header *table;
	struct acpi_subtable_header *entry;
	size_t pos = sizeof(struct acpi_table_pcct);
	int ret = -EINVAL;
	u32 last = rx == MAX_PCC_SUBSPACES ? tx : max(tx, rx);
	u32 i;

	if (ACPI_FAILURE(acpi_get_table(ACPI_SIG_PCCT, 0, &table)))
		return -ENODEV;

	for (i = 0; i <= last; i++) {
		if (pos + sizeof(*entry) > table->length)
			goto out;
		entry = (void *)table + pos;
		if (entry->length < sizeof(*entry) || pos + entry->length > table->length)
			goto out;
		if (i == tx && entry->type != ACPI_PCCT_TYPE_EXT_PCC_MASTER_SUBSPACE)
			goto out;
		if (i == rx && entry->type != ACPI_PCCT_TYPE_EXT_PCC_SLAVE_SUBSPACE)
			goto out;
		pos += entry->length;
	}

	ret = 0;
out:
	acpi_put_table(table);
	return ret;
}

/*
 * _CRS memory resource 0 is reserved AMP RAM, separate from the
 * PCCT header regions. Command 0 signals queued messages in either direction.
 */
static int vmsg_pcc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct vmsg_pcc *bus;
	struct resource *ram, *display;
	u32 tx, rx = MAX_PCC_SUBSPACES;
	int ret;

	if (device_property_read_u32(dev, "tx-subspace-id", &tx) ||
	    tx >= MAX_PCC_SUBSPACES)
		return -EINVAL;
	if (device_property_present(dev, "rx-subspace-id") &&
	    (device_property_read_u32(dev, "rx-subspace-id", &rx) ||
	     rx >= MAX_PCC_SUBSPACES || tx == rx))
		return -EINVAL;

	ret = vmsg_pcc_check_channels(tx, rx);
	if (ret)
		return dev_err_probe(dev, ret, "Expected PCC type 3 TX and type 4 RX\n");

	bus = devm_kzalloc(dev, sizeof(*bus), GFP_KERNEL);
	if (!bus)
		return -ENOMEM;

	ram = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!ram || resource_size(ram) < sizeof(*bus->amp.shmem.layout))
		return -EINVAL;

	if (device_property_read_bool(dev, "boot-framebuffer-shared")) {
		display = platform_get_resource(pdev, IORESOURCE_MEM, 1);
		if (!display || display->end < display->start ||
		    !PAGE_ALIGNED(display->start) || !PAGE_ALIGNED(resource_size(display)) ||
		    resource_overlaps(display, ram))
			return -EINVAL;
		bus->amp.display_aperture = display;
	}

	bus->amp.dev = dev;
	bus->amp.ops = &vmsg_pcc_ops;
	bus->amp.shmem.layout_size = resource_size(ram);
	/* _CCA describes whether the peer can snoop the host cache. */
	bus->amp.shmem.noncoherent = !dev_is_dma_coherent(dev);
	bus->amp.shmem.layout = devm_memremap(dev, ram->start, resource_size(ram),
					      bus->amp.shmem.noncoherent ?
					      MEMREMAP_WC : MEMREMAP_WB);
	if (IS_ERR(bus->amp.shmem.layout))
		return PTR_ERR(bus->amp.shmem.layout);

	INIT_WORK(&bus->notify, vmsg_pcc_notify);
	bus->tx_client.dev = dev;
	bus->tx_client.tx_block = true;
	bus->tx_client.tx_tout = 1000;
	bus->tx = pcc_mbox_request_channel(&bus->tx_client, tx);
	if (IS_ERR(bus->tx))
		return dev_err_probe(dev, PTR_ERR(bus->tx), "PCC TX unavailable\n");

	if (bus->tx->shmem_size < sizeof(struct acpi_pcct_ext_pcc_shared_memory) ||
	    !bus->tx->mchan->mbox->txdone_irq || bus->tx->max_access_rate) {
		ret = -EOPNOTSUPP;
		goto free_tx;
	}

	if (rx == MAX_PCC_SUBSPACES) {
		INIT_DELAYED_WORK(&bus->poll, vmsg_pcc_poll);
	} else {
		bus->rx_client.dev = dev;
		bus->rx_client.rx_callback = vmsg_pcc_receive;
		bus->rx = pcc_mbox_request_channel(&bus->rx_client, rx);
		if (IS_ERR(bus->rx)) {
			ret = dev_err_probe(dev, PTR_ERR(bus->rx), "PCC RX unavailable\n");
			goto free_tx;
		}
	}

	platform_set_drvdata(pdev, bus);
	ret = virtio_msg_amp_register(&bus->amp);
	if (!ret)
		return 0;

	vmsg_pcc_stop_rx(bus);
	cancel_work_sync(&bus->notify);
free_tx:
	pcc_mbox_free_channel(bus->tx);
	return ret;
}

static void vmsg_pcc_remove(struct platform_device *pdev)
{
	struct vmsg_pcc *bus = platform_get_drvdata(pdev);

	vmsg_pcc_stop_rx(bus);
	virtio_msg_amp_unregister(&bus->amp);
	cancel_work_sync(&bus->notify);
	pcc_mbox_free_channel(bus->tx);
}

static const struct acpi_device_id vmsg_pcc_match[] = {
	{ "LNRO0006" },
	{}
};
MODULE_DEVICE_TABLE(acpi, vmsg_pcc_match);

static struct platform_driver vmsg_pcc_driver = {
	.probe = vmsg_pcc_probe,
	.remove = vmsg_pcc_remove,
	.driver = {
		.name = "virtio-msg-pcc",
		.acpi_match_table = vmsg_pcc_match,
	},
};
module_platform_driver(vmsg_pcc_driver);

MODULE_DESCRIPTION("Virtio-msg AMP over ACPI PCC");
MODULE_LICENSE("GPL");
