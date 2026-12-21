#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/inet.h>
#include <linux/interrupt.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/nsproxy.h>
#include <net/net_namespace.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/skbuff.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include <dt-bindings/clock/mt6853-clk.h>

#include "pecm30-dpmaif-hw.h"
#include "pecm30-dpmaif-guard.h"
#include "pecm30-dpmaif-ims-rx.h"
#include "pecm30-ims-ra-prefix.h"
#include "pecm30-ims-ra-slot.h"

struct dpmaif_buffer {
	void *allocation;
	void *data;
	dma_addr_t address;
	bool consumed;
};

struct dpmaif_bat_queue {
	struct pecm30_dpmaif_bat *ring;
	dma_addr_t address;
	struct dpmaif_buffer **buffers;
	u32 size;
	u32 write_index;
	u32 release_index;
};

struct dpmaif_tx_slot {
	struct sk_buff *packet;
	dma_addr_t address;
	u32 length;
};

struct dpmaif_tx_queue {
	struct pecm30_dpmaif_drb *ring;
	dma_addr_t address;
	struct dpmaif_tx_slot *slots;
	u32 write_index;
	u32 release_index;
};

struct dpmaif_device {
	struct platform_device *platform;
	struct device *parent;
	struct module *parent_owner;
	struct net_device *netdev;
	struct net *ims_net;
	u32 tx_queue;
	u32 mapping_generation;
	u32 rx_generation;
	struct pecm30_ims_ra_slot ra;
	bool ims_held;
	bool clocks_stopped;
	u32 park_stage;
	struct pecm30_dpmaif_hw hw;
	struct clk *clocks[2];
	struct dpmaif_bat_queue bat[2];
	struct dpmaif_tx_queue tx[4];
	struct pecm30_dpmaif_pit *pit;
	dma_addr_t pit_address;
	u32 pit_read;
	u16 pit_sequence;
	u64 pit_wait_started;
	u32 dummy_count;
	bool dummy_reload;
	bool irq_enabled;
	bool pinned;
	bool hardware_touched;
	bool started;
	struct sk_buff *rx_packet;
	u8 rx_channel;
	bool rx_drop;
	bool rx_message;
	struct sk_buff_head pending;
	struct delayed_work service;
	struct mutex lock;
	spinlock_t guard_lock;
	struct pecm30_dpmaif_guard guard;
	int irq;
};

static struct dpmaif_device *dpmaif;
static DEFINE_MUTEX(control_lock);
static unsigned int netif;
static bool ims_only;
static bool ims_slaac;
static u32 probe_source;
static char *probe_target;
static bool running;
static bool probe;
static bool faulted;
static bool lhif_mapping;
static int last_error;
static unsigned long interrupts;
static unsigned long ul_not_ready_events;
static unsigned long ul_power_not_ready_events;
static unsigned long tx_packets;
static unsigned long rx_packets;
static unsigned long rx_fragments;
static unsigned long rx_dummies;
static unsigned long rx_bytes;
static unsigned long tx_bytes;
static unsigned long tx_reclaimed;
static unsigned long rx_dropped;
static unsigned long tx_dropped;

module_param(netif, uint, 0444);
module_param(ims_only, bool, 0444);
module_param(ims_slaac, bool, 0444);
module_param(probe_target, charp, 0444);
module_param(faulted, bool, 0444);
module_param(lhif_mapping, bool, 0444);
module_param(last_error, int, 0444);
module_param(interrupts, ulong, 0444);
module_param(ul_not_ready_events, ulong, 0444);
module_param(ul_power_not_ready_events, ulong, 0444);
module_param(tx_packets, ulong, 0444);
module_param(rx_packets, ulong, 0444);
module_param(rx_fragments, ulong, 0444);
module_param(rx_dummies, ulong, 0444);
module_param(rx_bytes, ulong, 0444);
module_param(tx_bytes, ulong, 0444);
module_param(tx_reclaimed, ulong, 0444);
module_param(rx_dropped, ulong, 0444);
module_param(tx_dropped, ulong, 0444);

static bool dpmaif_ims_private(struct dpmaif_device *device)
{
	return device->ims_net && !net_eq(device->ims_net, &init_net) &&
		device->netdev && device->netdev->netns_immutable &&
		net_eq(dev_net(device->netdev), device->ims_net) &&
		device->netdev->reg_state == NETREG_REGISTERED;
}

static int dpmaif_remap_queue(unsigned int interface, unsigned int queue)
{
	struct dpmaif_device *device;
	int result = 0;

	mutex_lock(&control_lock);
	device = READ_ONCE(dpmaif);
	if (!device || interface != netif) {
		result = -ENODEV;
		goto control_unlock;
	}
	mutex_lock(&device->lock);
	if (!running || faulted)
		result = -ENETDOWN;
	else if (queue != (ims_only ? 3 : 2))
		result = -EOPNOTSUPP;
	else if (ims_only && (interface || device->ims_held || !dpmaif_ims_private(device) || !device->irq_enabled ||
		 !device->hardware_touched || !device->pinned || device->guard.source ||
		 device->guard.target || device->guard.armed || device->guard.tx_bytes ||
		 !skb_queue_empty(&device->pending)))
		result = -EPERM;
	else if (probe || device->guard.used || tx_packets || device->mapping_generation == U32_MAX)
		result = -EBUSY;
	else {
		device->tx_queue = queue == 3 ? 3 : 0;
		device->mapping_generation++;
		device->rx_generation = 0;
		memset(&device->ra, 0, sizeof(device->ra));
		WRITE_ONCE(lhif_mapping, true);
	}
	mutex_unlock(&device->lock);
control_unlock:
	mutex_unlock(&control_lock);
	return result;
}

int pecm30_dpmaif_remap_queue(unsigned int interface, unsigned int queue);

int pecm30_dpmaif_remap_queue(unsigned int interface, unsigned int queue)
{
	return dpmaif_remap_queue(interface, queue);
}
EXPORT_SYMBOL_GPL(pecm30_dpmaif_remap_queue);

static int dpmaif_stop_locked(struct dpmaif_device *device)
{
	int result;

	if (device->park_stage || (ims_only && device->ims_held))
		return -EBUSY;
	netif_carrier_off(device->netdev);
	device->rx_generation = 0;
	memset(&device->ra, 0, sizeof(device->ra));
	WRITE_ONCE(lhif_mapping, false);
	WRITE_ONCE(probe, false);
	spin_lock_bh(&device->guard_lock);
	device->guard.armed = false;
	spin_unlock_bh(&device->guard_lock);
	if (!device->hardware_touched)
		return 0;
	dpmaif_hw_mask(&device->hw);
	if (device->irq_enabled) {
		disable_irq(device->irq);
		device->irq_enabled = false;
	}
	result = dpmaif_hw_stop(&device->hw);
	if (result) {
		faulted = true;
		last_error = result;
		dev_err(&device->platform->dev,
			"DMA stop not confirmed (%d); retaining buffers, clocks and module pin\n", result);
		return result;
	}
	WRITE_ONCE(running, false);
	device->hardware_touched = false;
	skb_queue_purge(&device->pending);
	if (device->pinned) {
		device->pinned = false;
		module_put(THIS_MODULE);
	}
	return 0;
}

static int dpmaif_refill_bat(struct dpmaif_device *device, unsigned int fragment)
{
	struct dpmaif_bat_queue *queue = &device->bat[fragment];
	u32 count = 0;

	while (count < PECM30_DPMAIF_BAT_ENTRIES - 1) {
		struct dpmaif_buffer *buffer = queue->buffers[queue->release_index];

		if (!buffer || !buffer->consumed)
			break;
		if (queue->buffers[queue->write_index])
			return -EUCLEAN;
		buffer->consumed = false;
		queue->buffers[queue->write_index] = buffer;
		queue->buffers[queue->release_index] = NULL;
		pecm30_dpmaif_encode_bat(&queue->ring[queue->write_index], buffer->address, queue->size);
		queue->write_index = (queue->write_index + 1) % PECM30_DPMAIF_BAT_ENTRIES;
		queue->release_index = (queue->release_index + 1) % PECM30_DPMAIF_BAT_ENTRIES;
		count++;
	}
	if (!count)
		return 0;
	dma_wmb();
	return dpmaif_command(device->hw.pd + 0x100, DPMAIF_PD_DL_BAT_ADD,
		BIT(31) | (fragment ? BIT(16) : 0) | count);
}

static bool dpmaif_ra_owned(struct dpmaif_device *device)
{
	return ims_only && ims_slaac && !netif && !probe && !faulted && running &&
		device->mapping_generation && lhif_mapping && device->tx_queue == 3 &&
		device->hardware_touched && device->pinned && device->irq_enabled &&
		!device->ims_held && dpmaif_ims_private(device) && !device->guard.armed &&
		!device->guard.used && !device->guard.source && !device->guard.target &&
		!device->guard.tx_bytes && !tx_packets && skb_queue_empty(&device->pending);
}

static const char *dpmaif_ra_receive(struct dpmaif_device *device, struct sk_buff *packet)
{
	u32 generation = device->rx_generation;

	device->rx_generation = 0;
	if (!generation || generation != device->mapping_generation)
		return "mapping";
	if (device->rx_drop || device->rx_channel || !dpmaif_ra_owned(device))
		return "guard";
	return pecm30_ims_ra_capture(&device->ra, packet->data, packet->len, generation,
				     ktime_get_boottime_ns());
}

static int dpmaif_receive_payload(struct dpmaif_device *device,
				  const struct pecm30_dpmaif_rx_info *info)
{
	struct device *dma_device = &device->platform->dev;
	struct dpmaif_bat_queue *queue = &device->bat[info->fragment];
	struct dpmaif_buffer *buffer;
	u32 offset;
	int result;

	if (!device->rx_message || info->buffer_id >= PECM30_DPMAIF_BAT_ENTRIES)
		return -EPROTO;
	buffer = queue->buffers[info->buffer_id];
	if (!buffer || buffer->consumed)
		return -EUCLEAN;
	result = pecm30_dpmaif_rx_bounds(info, buffer->address, queue->size, &offset);
	if (result)
		return result;
	if (!info->fragment && device->rx_packet)
		return -EPROTO;
	if (info->fragment && !device->rx_packet)
		return -EPROTO;
	if (!info->fragment) {
		device->rx_packet = alloc_skb(3080 + NET_IP_ALIGN, GFP_KERNEL);
		if (!device->rx_packet)
			return -ENOMEM;
		skb_reserve(device->rx_packet, NET_IP_ALIGN);
	}
	if (info->length > skb_tailroom(device->rx_packet))
		return -EMSGSIZE;
	dma_sync_single_for_cpu(dma_device, buffer->address, queue->size, DMA_FROM_DEVICE);
	skb_put_data(device->rx_packet, buffer->data + offset, info->length);
	dma_sync_single_for_device(dma_device, buffer->address, queue->size, DMA_FROM_DEVICE);
	buffer->consumed = true;
	if (info->fragment || info->continued)
		device->rx_generation = 0;
	rx_bytes += info->length;
	if (info->fragment)
		rx_fragments++;
	spin_lock_bh(&device->guard_lock);
	device->guard.rx_bytes = min_t(u32, PECM30_DPMAIF_BYTE_BUDGET,
		device->guard.rx_bytes + info->length);
	spin_unlock_bh(&device->guard_lock);
	if (!info->continued) {
		struct sk_buff *packet = device->rx_packet;
		const char *ra_status = "disabled";
		bool deliver;

		device->rx_packet = NULL;
		if (ims_only && ims_slaac)
			ra_status = dpmaif_ra_receive(device, packet);
		spin_lock_bh(&device->guard_lock);
		deliver = !ims_only && dpmaif_probe_rx(&device->guard, packet->data, packet->len,
			ktime_get_boottime_ns());
		spin_unlock_bh(&device->guard_lock);
		deliver = deliver && device->rx_channel == netif && !device->rx_drop &&
			netif_running(device->netdev);
		if (ims_only && rx_packets < 16)
			dev_info(&device->platform->dev,
				 "IMS RX length=%u class=%u channel=%u drop=%u generation=%u held=%u ra=%s\n",
				 packet->len, dpmaif_ims_classify(packet->data, packet->len),
				 device->rx_channel, device->rx_drop, device->mapping_generation,
				 device->ims_held, ra_status);
		else if (!ims_only && rx_packets < 3 && packet->len)
			dev_info(&device->platform->dev,
				"RX metadata length=%u header=%02x protocol=%u ip_length=%u channel=%u drop=%u deliver=%u\n",
				packet->len, packet->data[0], packet->len >= 10 ? packet->data[9] : 0,
				packet->len >= 4 ? dpmaif_packet_u16(packet->data + 2) : 0,
				device->rx_channel, device->rx_drop, deliver);
		rx_packets++;
		if (deliver) {
			packet->dev = device->netdev;
			packet->protocol = htons(ETH_P_IP);
			skb_reset_network_header(packet);
			packet->ip_summed = CHECKSUM_NONE;
			device->netdev->stats.rx_packets++;
			device->netdev->stats.rx_bytes += packet->len;
			netif_rx(packet);
		} else {
			rx_dropped++;
			device->netdev->stats.rx_dropped++;
			dev_kfree_skb(packet);
		}
	}
	return 0;
}

static int dpmaif_receive(struct dpmaif_device *device)
{
	u32 write_index = readl(device->hw.ao + 0x400 + DPMAIF_AO_DL_PIT_STA2) & 0xffff;
	u32 count = 0;
	int result;

	if (write_index >= PECM30_DPMAIF_PIT_ENTRIES)
		return -ERANGE;
	dma_rmb();
	while (device->pit_read != write_index && count < 128) {
		struct pecm30_dpmaif_pit *entry = &device->pit[device->pit_read];
		struct pecm30_dpmaif_rx_info info;
		u16 sequence = le32_to_cpu(READ_ONCE(entry->word[3])) & 0xffff;

		if (sequence != device->pit_sequence) {
			u64 now = ktime_get_boottime_ns();

			if (!device->pit_wait_started)
				device->pit_wait_started = now;
			if (now - device->pit_wait_started >= 2000000000ULL) {
				struct pecm30_dpmaif_pit *next =
					&device->pit[(device->pit_read + 1) % PECM30_DPMAIF_PIT_ENTRIES];

				dev_err(&device->platform->dev,
					"PIT publication timed out index=%u producer=%u expected=%u observed=%u\n",
					device->pit_read, write_index, device->pit_sequence, sequence);
				dev_err(&device->platform->dev,
					"PIT unpublished words=%08x/%08x/%08x/%08x next=%08x/%08x/%08x/%08x ao2=%08x ao3=%08x pd8=%08x md_dummy=%08x\n",
					le32_to_cpu(READ_ONCE(entry->word[0])), le32_to_cpu(READ_ONCE(entry->word[1])),
					le32_to_cpu(READ_ONCE(entry->word[2])), le32_to_cpu(READ_ONCE(entry->word[3])),
					le32_to_cpu(READ_ONCE(next->word[0])), le32_to_cpu(READ_ONCE(next->word[1])),
					le32_to_cpu(READ_ONCE(next->word[2])), le32_to_cpu(READ_ONCE(next->word[3])),
					readl(device->hw.ao + 0x400 + DPMAIF_AO_DL_PIT_STA2),
					readl(device->hw.ao + 0x400 + DPMAIF_AO_DL_PIT_STA3),
					readl(device->hw.pd + 0x100 + DPMAIF_PD_DL_STA8),
					readl(device->hw.pd + NRL2_DPMAIF_UL_RESERVE_RW));
				for (u32 sample = 0; sample < 12; sample++) {
					u32 index = (device->pit_read + PECM30_DPMAIF_PIT_ENTRIES - 2 + sample) %
						PECM30_DPMAIF_PIT_ENTRIES;
					struct pecm30_dpmaif_pit *snapshot = &device->pit[index];

					dev_err(&device->platform->dev,
						"PIT snapshot index=%u words=%08x/%08x/%08x/%08x\n", index,
						le32_to_cpu(READ_ONCE(snapshot->word[0])),
						le32_to_cpu(READ_ONCE(snapshot->word[1])),
						le32_to_cpu(READ_ONCE(snapshot->word[2])),
						le32_to_cpu(READ_ONCE(snapshot->word[3])));
				}
				return -ETIMEDOUT;
			}
			break;
		}
		device->pit_wait_started = 0;
		dma_rmb();

		pecm30_dpmaif_decode_pit(entry, &info);
		if (info.ignore) {
			device->rx_generation = 0;
			rx_dummies++;
			device->dummy_count++;
			device->dummy_reload |= !!(le32_to_cpu(entry->word[3]) & BIT(23));
		} else if (info.message) {
			if (device->rx_packet)
				return -EPROTO;
			device->rx_message = true;
			device->rx_generation = device->mapping_generation;
			device->rx_channel = info.channel;
			device->rx_drop = info.drop || info.error;
		} else {
			result = dpmaif_receive_payload(device, &info);
			if (result) {
				dev_err(&device->platform->dev,
					"PIT error=%d index=%u producer=%u words=%08x/%08x/%08x/%08x metadata=%u partial=%u\n",
					result, device->pit_read, write_index, le32_to_cpu(entry->word[0]),
					le32_to_cpu(entry->word[1]), le32_to_cpu(entry->word[2]),
					le32_to_cpu(entry->word[3]), device->rx_message,
					!!device->rx_packet);
				dev_err(&device->platform->dev,
					"PIT state ao2=%08x ao3=%08x pd8=%08x head0=%08x/%08x/%08x/%08x head1=%08x/%08x/%08x/%08x\n",
					readl(device->hw.ao + 0x400 + DPMAIF_AO_DL_PIT_STA2),
					readl(device->hw.ao + 0x400 + DPMAIF_AO_DL_PIT_STA3),
					readl(device->hw.pd + 0x100 + DPMAIF_PD_DL_STA8),
					le32_to_cpu(device->pit[0].word[0]), le32_to_cpu(device->pit[0].word[1]),
					le32_to_cpu(device->pit[0].word[2]), le32_to_cpu(device->pit[0].word[3]),
					le32_to_cpu(device->pit[1].word[0]), le32_to_cpu(device->pit[1].word[1]),
					le32_to_cpu(device->pit[1].word[2]), le32_to_cpu(device->pit[1].word[3]));
				return result;
			}
		}
		device->pit_read = (device->pit_read + 1) % PECM30_DPMAIF_PIT_ENTRIES;
		device->pit_sequence++;
		count++;
		if (device->guard.rx_bytes + device->guard.tx_bytes >= PECM30_DPMAIF_BYTE_BUDGET)
			return -EDQUOT;
	}
	if (count) {
		result = dpmaif_refill_bat(device, 1);
		if (result)
			return result;
		result = dpmaif_refill_bat(device, 0);
		if (result)
			return result;
		dma_wmb();
		result = dpmaif_command(device->hw.pd + 0x100,
			DPMAIF_PD_DL_PIT_ADD, BIT(31) | count);
		if (result)
			return result;
	}
	if (device->dummy_reload) {
		result = dpmaif_hw_reload_dummy(&device->hw, device->dummy_count);
		if (result < 0)
			return result;
		if (result) {
			device->dummy_reload = false;
			device->dummy_count = 0;
		}
	}
	return 0;
}

static int dpmaif_transmit(struct dpmaif_device *device)
{
	struct device *dma_device = &device->platform->dev;
	u32 number = device->tx_queue;
	struct dpmaif_tx_queue *queue = &device->tx[number];
	u32 hardware_index, count;
	struct sk_buff *packet;
	int result;

	if (ims_only && !skb_queue_empty(&device->pending))
		return -EPERM;
	result = pecm30_dpmaif_drb_index(readl(device->hw.ao + DPMAIF_ULQ_STA0_n(number)) >> 16,
		&hardware_index);
	if (result)
		return result;
	count = (hardware_index + PECM30_DPMAIF_DRB_ENTRIES - queue->release_index) %
		PECM30_DPMAIF_DRB_ENTRIES;
	if (count > (queue->write_index + PECM30_DPMAIF_DRB_ENTRIES - queue->release_index) %
	    PECM30_DPMAIF_DRB_ENTRIES)
		return -EUCLEAN;
	while (queue->release_index != hardware_index) {
		struct dpmaif_tx_slot *slot = &queue->slots[queue->release_index];

		if (slot->packet) {
			dma_unmap_single(dma_device, slot->address, slot->length, DMA_TO_DEVICE);
			dev_kfree_skb(slot->packet);
			slot->packet = NULL;
			tx_reclaimed++;
		}
		queue->release_index = (queue->release_index + 1) % PECM30_DPMAIF_DRB_ENTRIES;
	}
	while ((packet = skb_dequeue(&device->pending))) {
		struct pecm30_dpmaif_drb entries[2];
		u32 free_entries = (queue->release_index + PECM30_DPMAIF_DRB_ENTRIES -
			queue->write_index - 1) % PECM30_DPMAIF_DRB_ENTRIES;
		u32 payload_index = (queue->write_index + 1) % PECM30_DPMAIF_DRB_ENTRIES;
		dma_addr_t address;

		if (free_entries < 2) {
			skb_queue_head(&device->pending, packet);
			break;
		}
		address = dma_map_single(dma_device, packet->data, packet->len, DMA_TO_DEVICE);
		if (dma_mapping_error(dma_device, address)) {
			dev_kfree_skb(packet);
			return -EIO;
		}
		result = pecm30_dpmaif_encode_tx(entries, address, packet->len, netif);
		if (result) {
			dma_unmap_single(dma_device, address, packet->len, DMA_TO_DEVICE);
			dev_kfree_skb(packet);
			return result;
		}
		queue->ring[queue->write_index] = entries[0];
		queue->ring[payload_index] = entries[1];
		queue->slots[payload_index] = (struct dpmaif_tx_slot) {
			.packet = packet, .address = address, .length = packet->len,
		};
		queue->write_index = (payload_index + 1) % PECM30_DPMAIF_DRB_ENTRIES;
		dma_wmb();
		result = dpmaif_command(device->hw.pd, DPMAIF_ULQ_ADD_DESC_CH_n(number), BIT(31) | 4);
		if (result)
			return result;
		tx_packets++;
		tx_bytes += packet->len;
		device->netdev->stats.tx_packets++;
		device->netdev->stats.tx_bytes += packet->len;
	}
	return 0;
}

static void dpmaif_service(struct work_struct *work)
{
	struct dpmaif_device *device = container_of(to_delayed_work(work), struct dpmaif_device, service);
	u32 uplink, downlink, busy;
	int result = 0;

	mutex_lock(&device->lock);
	if (!running || faulted)
		goto unlock;
	uplink = readl(device->hw.pd + 0x400 + DPMAIF_PD_AP_UL_L2TISAR0);
	downlink = readl(device->hw.pd + 0x400 + DPMAIF_PD_AP_DL_L2TISAR0);
	writel(uplink, device->hw.pd + 0x400 + DPMAIF_PD_AP_UL_L2TISAR0);
	writel(downlink, device->hw.pd + 0x400 + DPMAIF_PD_AP_DL_L2TISAR0);
	busy = readl(device->hw.pd + 0x400 + DPMAIF_PD_AP_IP_BUSY);
	writel(busy, device->hw.pd + 0x400 + DPMAIF_PD_AP_IP_BUSY);
	if (uplink & DPMAIF_UL_INT_MD_NOTREADY_MSK)
		ul_not_ready_events++;
	if (uplink & DPMAIF_UL_INT_MD_PWR_NOTREADY_MSK)
		ul_power_not_ready_events++;
	if (dpmaif_hw_irq_fault(uplink, downlink)) {
		dev_err(&device->platform->dev, "DMA interrupt error ul=%08x dl=%08x\n", uplink, downlink);
		result = -EIO;
		goto stop;
	}
	if (probe && ktime_get_boottime_ns() >= device->guard.deadline) {
		dev_info(&device->platform->dev, "10-second probe window expired\n");
		goto stop;
	}
	result = dpmaif_receive(device);
	if (!result)
		result = dpmaif_transmit(device);
	if (result)
		goto stop;
	dpmaif_hw_unmask(&device->hw);
	schedule_delayed_work(&device->service, msecs_to_jiffies(5));
	goto unlock;
stop:
	if (result) {
		last_error = result;
		faulted = true;
		dev_err(&device->platform->dev, "data service stopped: %d\n", result);
	}
	if (ims_only && device->ims_held) {
		WRITE_ONCE(running, false);
		dpmaif_hw_mask(&device->hw);
		if (device->irq_enabled) {
			disable_irq(device->irq);
			device->irq_enabled = false;
		}
		goto unlock;
	}
	dpmaif_stop_locked(device);
unlock:
	mutex_unlock(&device->lock);
}

static irqreturn_t dpmaif_interrupt(int irq, void *data)
{
	struct dpmaif_device *device = data;
	u32 busy;

	if (!READ_ONCE(running))
		return IRQ_NONE;
	interrupts++;
	dpmaif_hw_mask(&device->hw);
	busy = readl(device->hw.pd + 0x400 + DPMAIF_PD_AP_IP_BUSY);
	writel(busy, device->hw.pd + 0x400 + DPMAIF_PD_AP_IP_BUSY);
	mod_delayed_work(system_wq, &device->service, 0);
	return IRQ_HANDLED;
}

static netdev_tx_t dpmaif_start_xmit(struct sk_buff *packet, struct net_device *netdev)
{
	struct dpmaif_device *device = *(struct dpmaif_device **)netdev_priv(netdev);
	u8 bytes[PECM30_DPMAIF_PROBE_LENGTH];
	bool allow = false;

	if (!ims_only && READ_ONCE(running) && !READ_ONCE(faulted) &&
	    packet->len == sizeof(bytes) && skb_queue_len(&device->pending) < 3 &&
	    !skb_copy_bits(packet, 0, bytes, sizeof(bytes)) && !skb_linearize(packet)) {
		spin_lock_bh(&device->guard_lock);
		allow = dpmaif_probe_tx(&device->guard, bytes, packet->len, ktime_get_boottime_ns());
		spin_unlock_bh(&device->guard_lock);
	}
	if (!allow) {
		tx_dropped++;
		netdev->stats.tx_dropped++;
		dev_kfree_skb(packet);
	} else {
		skb_queue_tail(&device->pending, packet);
		mod_delayed_work(system_wq, &device->service, 0);
	}
	return NETDEV_TX_OK;
}

static int dpmaif_open(struct net_device *netdev)
{
	struct dpmaif_device *device = *(struct dpmaif_device **)netdev_priv(netdev);

	if (ims_only && READ_ONCE(device->ims_held))
		return -EPERM;
	if (READ_ONCE(running) && !READ_ONCE(faulted))
		netif_carrier_on(netdev);
	netif_start_queue(netdev);
	return 0;
}

static int dpmaif_close(struct net_device *netdev)
{
	struct dpmaif_device *device = *(struct dpmaif_device **)netdev_priv(netdev);

	if (ims_only && ims_slaac) {
		mutex_lock(&device->lock);
		device->rx_generation = 0;
		memset(&device->ra, 0, sizeof(device->ra));
		device->ra.invalid = true;
		mutex_unlock(&device->lock);
	}
	netif_stop_queue(netdev);
	netif_carrier_off(netdev);
	return 0;
}

static const struct net_device_ops dpmaif_netdev_ops = {
	.ndo_open = dpmaif_open,
	.ndo_stop = dpmaif_close,
	.ndo_start_xmit = dpmaif_start_xmit,
};

static void dpmaif_netdev_setup(struct net_device *netdev)
{
	netdev->netdev_ops = &dpmaif_netdev_ops;
	netdev->type = ARPHRD_NONE;
	netdev->flags = IFF_POINTOPOINT | IFF_NOARP;
	netdev->mtu = 1500;
	netdev->min_mtu = 68;
	netdev->max_mtu = 1500;
	netdev->hard_header_len = 0;
	netdev->addr_len = 0;
	netdev->tx_queue_len = 3;
}

static int dpmaif_set_run(const char *value, const struct kernel_param *parameter)
{
	struct dpmaif_device *device;
	bool enable;
	int result = kstrtobool(value, &enable);
	dma_addr_t transmit[4];

	if (result)
		return result;
	mutex_lock(&control_lock);
	device = READ_ONCE(dpmaif);
	if (!device) {
		result = enable ? -EAGAIN : 0;
		goto control_unlock;
	}
	if (device->park_stage || (ims_only && device->ims_held)) {
		result = -EBUSY;
		goto control_unlock;
	}
	if (!enable)
		cancel_delayed_work_sync(&device->service);
	mutex_lock(&device->lock);
	if (!enable) {
		result = dpmaif_stop_locked(device);
		goto unlock;
	}
	if (running || device->hardware_touched || faulted || device->started) {
		result = -EBUSY;
		goto unlock;
	}
	if (ims_only && (!dpmaif_ims_private(device) || !current->nsproxy ||
		!net_eq(current->nsproxy->net_ns, device->ims_net) || netif_running(device->netdev))) {
		result = -EPERM;
		goto unlock;
	}
	if (!dpmaif_hw_start_ready(&device->hw)) {
		dev_err(&device->platform->dev,
			"DMA start requires fresh idle AP queues and MD receive initialization; no shared reset performed\n");
		result = -EAGAIN;
		goto unlock;
	}
	__module_get(THIS_MODULE);
	device->started = true;
	device->pinned = true;
	device->hardware_touched = true;
	for (unsigned int queue = 0; queue < 4; queue++)
		transmit[queue] = device->tx[queue].address;
	result = dpmaif_hw_start(&device->hw, device->bat[0].address,
		device->bat[1].address, device->pit_address, transmit);
	if (result) {
		last_error = result;
		faulted = true;
		dpmaif_stop_locked(device);
		goto unlock;
	}
	WRITE_ONCE(running, true);
	enable_irq(device->irq);
	device->irq_enabled = true;
	dpmaif_hw_unmask(&device->hw);
	if (netif_running(device->netdev))
		netif_carrier_on(device->netdev);
	schedule_delayed_work(&device->service, 0);
	dev_info(&device->platform->dev, "DMA queues started; ordinary IP traffic remains blocked\n");
unlock:
	mutex_unlock(&device->lock);
control_unlock:
	mutex_unlock(&control_lock);
	return result;
}

static int dpmaif_set_probe(const char *value, const struct kernel_param *parameter)
{
	struct dpmaif_device *device;
	bool enable;
	int result = kstrtobool(value, &enable);

	if (result)
		return result;
	if (enable && ims_only)
		return -EPERM;
	mutex_lock(&control_lock);
	device = READ_ONCE(dpmaif);
	if (!device) {
		result = enable ? -EAGAIN : 0;
		goto control_unlock;
	}
	mutex_lock(&device->lock);
	if (!running || faulted || !netif_running(device->netdev)) {
		result = -ENETDOWN;
		goto unlock;
	}
	spin_lock_bh(&device->guard_lock);
	if (enable)
		result = dpmaif_probe_arm(&device->guard, ktime_get_boottime_ns());
	else
		device->guard.armed = false;
	if (!result)
		WRITE_ONCE(probe, enable);
	spin_unlock_bh(&device->guard_lock);
	if (!enable)
		skb_queue_purge(&device->pending);
unlock:
	mutex_unlock(&device->lock);
control_unlock:
	mutex_unlock(&control_lock);
	return result;
}

static const struct kernel_param_ops dpmaif_run_ops = {
	.set = dpmaif_set_run,
	.get = param_get_bool,
};

static const struct kernel_param_ops dpmaif_probe_ops = {
	.set = dpmaif_set_probe,
	.get = param_get_bool,
};

static int dpmaif_set_probe_source(const char *value, const struct kernel_param *parameter)
{
	struct pecm30_dpmaif_guard initial;
	struct dpmaif_device *device;
	const char *end;
	__be32 address;
	int result;

	if (ims_only)
		return -EPERM;
	if (!in4_pton(value, -1, (u8 *)&address, '\n', &end) ||
	    (*end && (*end != '\n' || end[1])))
		return -EINVAL;
	mutex_lock(&control_lock);
	device = READ_ONCE(dpmaif);
	if (device) {
		mutex_lock(&device->lock);
		spin_lock_bh(&device->guard_lock);
		result = faulted ? -EIO :
			dpmaif_probe_bind_source(&device->guard, be32_to_cpu(address));
		spin_unlock_bh(&device->guard_lock);
		mutex_unlock(&device->lock);
	} else {
		initial = (struct pecm30_dpmaif_guard) { .source = probe_source };
		result = dpmaif_probe_bind_source(&initial, be32_to_cpu(address));
	}
	if (!result)
		WRITE_ONCE(probe_source, be32_to_cpu(address));
	mutex_unlock(&control_lock);
	return result;
}

static int dpmaif_get_probe_source(char *buffer, const struct kernel_param *parameter)
{
	__be32 address = cpu_to_be32(READ_ONCE(probe_source));

	return scnprintf(buffer, PAGE_SIZE, "%pI4\n", &address);
}

static const struct kernel_param_ops dpmaif_probe_source_ops = {
	.set = dpmaif_set_probe_source,
	.get = dpmaif_get_probe_source,
};

module_param_cb(run, &dpmaif_run_ops, &running, 0600);
module_param_cb(probe, &dpmaif_probe_ops, &probe, 0600);
module_param_cb(probe_source, &dpmaif_probe_source_ops, NULL, 0600);

static int dpmaif_get_ims_binding(char *buffer, const struct kernel_param *parameter)
{
	struct dpmaif_device *device;
	int length = -ENODEV;

	mutex_lock(&control_lock);
	device = dpmaif;
	if (!ims_only || !device)
		goto unlock;
	mutex_lock(&device->lock);
	if (dpmaif_ims_private(device) && !probe && !device->guard.armed &&
	    !device->guard.used && !device->guard.source && !device->guard.target &&
	    !device->guard.tx_bytes && !tx_packets && skb_queue_empty(&device->pending))
		length = sysfs_emit(buffer, "netns=%u ifindex=%d run=%u ready=%u txq=%u generation=%u\n",
			device->ims_net->ns.inum, device->netdev->ifindex, running,
			running && device->hardware_touched && device->irq_enabled && device->pinned &&
			!faulted && !device->ims_held && lhif_mapping && device->tx_queue == 3,
			device->tx_queue, device->mapping_generation);
	mutex_unlock(&device->lock);
unlock:
	mutex_unlock(&control_lock);
	return length;
}

static const struct kernel_param_ops dpmaif_ims_binding_ops = {
	.get = dpmaif_get_ims_binding,
};
module_param_cb(ims_binding, &dpmaif_ims_binding_ops, NULL, 0400);

static int dpmaif_ra_access(struct dpmaif_device *device, struct net *owner,
			    u32 generation, char *buffer, u64 renewal)
{
	struct pecm30_ims_ra_slot *slot = &device->ra;
	struct sk_buff *packet;
	u64 now = ktime_get_boottime_ns();
	u32 length;

	if (!dpmaif_ra_owned(device) || !net_eq(owner, device->ims_net) ||
	    !netif_running(device->netdev))
		return -EPERM;
	if (slot->invalid)
		return -ESTALE;
	if (!slot->length && !slot->released)
		return buffer ? sysfs_emit(buffer, "waiting generation=%u\n",
					   device->mapping_generation) : -EAGAIN;
	if (!pecm30_ims_ra_current(slot, device->mapping_generation, now))
		return -ESTALE;
	if (buffer && !slot->released)
		slot->offered = true;
	if (buffer && slot->renewal)
		return sysfs_emit(buffer,
			"released generation=%u network=%08x%08x preferred=%u valid=%u mtu=%u received=%llu renew=%llu\n",
			slot->generation, dpmaif_packet_u32(slot->prefix.network),
			dpmaif_packet_u32(slot->prefix.network + 4), slot->prefix.preferred,
			slot->prefix.valid, slot->prefix.mtu, (unsigned long long)slot->received,
			(unsigned long long)slot->renewal);
	if (buffer)
		return sysfs_emit(buffer,
			"%s generation=%u network=%08x%08x preferred=%u valid=%u mtu=%u received=%llu\n",
			slot->released ? "released" : "ready", slot->generation,
			dpmaif_packet_u32(slot->prefix.network), dpmaif_packet_u32(slot->prefix.network + 4),
			slot->prefix.preferred, slot->prefix.valid, slot->prefix.mtu,
			(unsigned long long)slot->received);
	if (generation != slot->generation || slot->released != !!renewal || renewal != slot->renewal)
		return -EPERM;
	length = slot->wire_length;
	packet = alloc_skb(length + NET_IP_ALIGN, GFP_KERNEL);
	if (!packet)
		return -ENOMEM;
	skb_reserve(packet, NET_IP_ALIGN);
	skb_put_data(packet, slot->data, length);
	packet->dev = device->netdev;
	packet->protocol = htons(ETH_P_IPV6);
	skb_reset_network_header(packet);
	packet->ip_summed = CHECKSUM_NONE;
	now = ktime_get_boottime_ns();
	if (!pecm30_ims_ra_current(slot, generation, now)) {
		dev_kfree_skb(packet);
		return -ESTALE;
	}
	if (netif_rx(packet) != NET_RX_SUCCESS) {
		memset(slot, 0, sizeof(*slot));
		slot->invalid = true;
		return -EIO;
	}
	if (renewal)
		slot->received = renewal;
	slot->renewal = 0;
	slot->delivered = now;
	slot->released = true;
	slot->length = 0;
	device->netdev->stats.rx_packets++;
	device->netdev->stats.rx_bytes += length;
	return 0;
}

static int dpmaif_ra_locked(u32 generation, char *buffer, u64 renewal)
{
	int result = -ENODEV;

	if (!current->nsproxy)
		return -EPERM;
	mutex_lock(&control_lock);
	if (dpmaif) {
		rtnl_lock();
		mutex_lock(&dpmaif->lock);
		result = dpmaif_ra_access(dpmaif, current->nsproxy->net_ns, generation, buffer, renewal);
		mutex_unlock(&dpmaif->lock);
		rtnl_unlock();
	}
	mutex_unlock(&control_lock);
	return result;
}

static int dpmaif_ra_get(char *buffer, const struct kernel_param *parameter)
{
	return dpmaif_ra_locked(0, buffer, 0);
}

static int dpmaif_ra_set(const char *value, const struct kernel_param *parameter)
{
	char text[40], *cursor = text;
	u64 renewal = 0;
	u32 generation;

	if (strscpy(text, value, sizeof(text)) < 0)
		return -EINVAL;
	if (!strncmp(text, "renew:", 6)) {
		cursor += 6;
		if (kstrtou32(strsep(&cursor, ":"), 10, &generation) || !cursor ||
		    kstrtou64(cursor, 10, &renewal) || !renewal)
			return -EINVAL;
	} else if (kstrtou32(text, 10, &generation)) {
		return -EINVAL;
	}
	return generation ? dpmaif_ra_locked(generation, NULL, renewal) : -EINVAL;
}

static const struct kernel_param_ops dpmaif_ra_ops = {
	.get = dpmaif_ra_get,
	.set = dpmaif_ra_set,
};
module_param_cb(ims_ra, &dpmaif_ra_ops, NULL, 0600);

static int dpmaif_hold_locked(struct dpmaif_device *device, u32 generation, struct net *owner)
{
	if (!ims_only || !device || !dpmaif_ims_private(device) || !net_eq(owner, device->ims_net) ||
	    device->ims_held || !running || faulted || !device->pinned || !device->hardware_touched ||
	    !device->irq_enabled || netif_running(device->netdev) || !generation ||
	    generation != device->mapping_generation || !lhif_mapping || device->tx_queue != 3 ||
	    probe || device->guard.armed || device->guard.used || device->guard.source || device->guard.target ||
	    device->guard.tx_bytes || tx_packets || !skb_queue_empty(&device->pending))
		return -EPERM;
	WRITE_ONCE(device->ims_held, true);
	device->rx_generation = 0;
	memset(&device->ra, 0, sizeof(device->ra));
	WRITE_ONCE(lhif_mapping, false);
	return 0;
}

static int dpmaif_set_ims_hold(const char *value, const struct kernel_param *parameter)
{
	u32 generation;
	int result = kstrtou32(value, 10, &generation);

	if (result || !current->nsproxy)
		return -EINVAL;
	mutex_lock(&control_lock);
	if (dpmaif) {
		rtnl_lock();
		mutex_lock(&dpmaif->lock);
		result = dpmaif_hold_locked(dpmaif, generation, current->nsproxy->net_ns);
		mutex_unlock(&dpmaif->lock);
		rtnl_unlock();
	} else {
		result = -ENODEV;
	}
	mutex_unlock(&control_lock);
	return result;
}

static int dpmaif_get_ims_hold(char *buffer, const struct kernel_param *parameter)
{
	int result = -ENODEV;

	mutex_lock(&control_lock);
	if (dpmaif && ims_only)
		result = sysfs_emit(buffer, "%u\n", READ_ONCE(dpmaif->ims_held));
	mutex_unlock(&control_lock);
	return result;
}

static const struct kernel_param_ops dpmaif_ims_hold_ops = {
	.get = dpmaif_get_ims_hold,
	.set = dpmaif_set_ims_hold,
};
module_param_cb(ims_hold, &dpmaif_ims_hold_ops, NULL, 0600);

static bool dpmaif_md_off(void __iomem *spm, void __iomem *infra)
{
	return spm && infra && !(readl(spm + 0x16c) & BIT(0)) &&
		!(readl(spm + 0x300) & 5) && (readl(spm + 0x398) & 3) == 3 &&
		(readl(infra + 0x228) & BIT(7)) &&
		(readl(infra + 0xb90) & 0x101004) == 0x101004 &&
		!(readl(spm + 0x430) & BIT(0));
}

static int dpmaif_park_locked(struct dpmaif_device *device, u32 generation,
			      struct net *owner, void __iomem *spm, bool check_only)
{
	int result;

	if (!ims_only || !device || !dpmaif_ims_private(device) || !net_eq(owner, device->ims_net) ||
	    !device->ims_held || faulted || !device->pinned || !device->hardware_touched ||
	    device->clocks_stopped || (check_only && spm) ||
	    netif_running(device->netdev) || !generation || device->mapping_generation != generation ||
	    lhif_mapping || device->tx_queue != 3 || netif || probe || device->rx_packet ||
	    device->guard.armed || device->guard.used || device->guard.source || device->guard.target ||
	    device->guard.tx_bytes || tx_packets || tx_bytes || !skb_queue_empty(&device->pending))
		return -EPERM;
	if (!spm) {
		if (device->park_stage || !running || !device->irq_enabled)
			return -EBUSY;
		if (check_only)
			return 0;
		device->park_stage = 1;
		WRITE_ONCE(running, false);
		dpmaif_hw_mask(&device->hw);
		disable_irq(device->irq);
		device->irq_enabled = false;
		result = dpmaif_hw_drain(&device->hw);
		if (result) {
			faulted = true;
			last_error = result;
			return result;
		}
		device->park_stage = 2;
		return 0;
	}
	if (device->park_stage != 2 || running || device->irq_enabled)
		return -EBUSY;
	device->park_stage = 3;
	if (!dpmaif_md_off(spm, device->hw.infra))
		return -EIO;
	for (unsigned int index = 0; index < ARRAY_SIZE(device->clocks); index++)
		clk_disable_unprepare(device->clocks[index]);
	device->clocks_stopped = true;
	dpmaif_update(device->hw.infra_mem, 0, BIT(10), 0);
	if ((readl(device->hw.infra_mem) & BIT(10)) || !dpmaif_md_off(spm, device->hw.infra))
		return -EIO;
	dpmaif_hw_reset_domains(&device->hw);
	if ((readl(device->hw.infra_mem) & BIT(10)) || !dpmaif_md_off(spm, device->hw.infra))
		return -EIO;
	device->hardware_touched = false;
	device->park_stage = 4;
	device->pinned = false;
	module_put(THIS_MODULE);
	return 0;
}

int pecm30_dpmaif_ims_park(struct module *parent, u32 generation, void __iomem *spm, bool check_only);

int pecm30_dpmaif_ims_park(struct module *parent, u32 generation, void __iomem *spm, bool check_only)
{
	int result = -EPERM;

	if (!current->nsproxy || !parent || !generation)
		return -EINVAL;
	mutex_lock(&control_lock);
	if (dpmaif && parent == dpmaif->parent_owner) {
		rtnl_lock();
		mutex_lock(&dpmaif->lock);
		result = dpmaif_park_locked(dpmaif, generation, current->nsproxy->net_ns, spm, check_only);
		mutex_unlock(&dpmaif->lock);
		rtnl_unlock();
		if (!check_only && dpmaif->park_stage)
			cancel_delayed_work_sync(&dpmaif->service);
	}
	mutex_unlock(&control_lock);
	return result;
}
EXPORT_SYMBOL_GPL(pecm30_dpmaif_ims_park);

static int dpmaif_get_status(char *buffer, const struct kernel_param *parameter)
{
	struct dpmaif_device *device;
	int length;

	mutex_lock(&control_lock);
	device = READ_ONCE(dpmaif);
	if (!device) {
		length = scnprintf(buffer, PAGE_SIZE, "not bound\n");
		goto control_unlock;
	}
	mutex_lock(&device->lock);
	if (device->park_stage) {
		length = sysfs_emit(buffer, "park=%u generation=%u run=%u touched=%u pinned=%u enabled=%u fault=%u error=%d\n",
			device->park_stage, device->mapping_generation, running, device->hardware_touched,
			device->pinned, device->irq_enabled, faulted, last_error);
		mutex_unlock(&device->lock);
		goto control_unlock;
	}
	length = scnprintf(buffer, PAGE_SIZE,
		"run=%u touched=%u pinned=%u irq=%d enabled=%u fault=%u error=%d "
		"pit_sw=%u pit_hw=%08x md_pit_init=%08x bat_w=%u bat_rel=%u frag_w=%u frag_rel=%u "
		"ul_arb=%08x ul_index=%08x ul_state=%08x dl_state=%08x "
		"ul_irq=%08x dl_irq=%08x ul_mask=%08x dl_mask=%08x budget_rx=%u budget_tx=%u\n",
		running, device->hardware_touched, device->pinned, device->irq,
		device->irq_enabled, faulted, last_error,
		device->pit_read, readl(device->hw.ao + 0x400 + DPMAIF_AO_DL_PIT_STA2),
		readl(device->hw.md_misc + NRL2_DPMAIF_PD_MD_DL_RB_PIT_INIT),
		device->bat[0].write_index, device->bat[0].release_index,
		device->bat[1].write_index, device->bat[1].release_index,
		readl(device->hw.ao + NRL2_DPMAIF_AO_UL_CHNL_ARB0),
		readl(device->hw.ao + DPMAIF_ULQ_STA0_n(device->tx_queue)),
		readl(device->hw.pd + DPMAIF_PD_UL_DBG_STA2),
		readl(device->hw.pd + 0x100 + DPMAIF_PD_DL_DBG_STA1),
		readl(device->hw.pd + 0x400 + DPMAIF_PD_AP_UL_L2TISAR0),
		readl(device->hw.pd + 0x400 + DPMAIF_PD_AP_DL_L2TISAR0),
		readl(device->hw.ao + NRL2_DPMAIF_AO_UL_AP_L2TIMR0),
		readl(device->hw.ao + NRL2_DPMAIF_AO_UL_APDL_L2TIMR0),
		READ_ONCE(device->guard.rx_bytes), READ_ONCE(device->guard.tx_bytes));
	mutex_unlock(&device->lock);
control_unlock:
	mutex_unlock(&control_lock);
	return length;
}

static const struct kernel_param_ops dpmaif_status_ops = {
	.get = dpmaif_get_status,
};

module_param_cb(status, &dpmaif_status_ops, NULL, 0444);

static void dpmaif_free_rings(struct dpmaif_device *device)
{
	struct device *dma_device = &device->platform->dev;

	dev_kfree_skb(device->rx_packet);
	skb_queue_purge(&device->pending);
	for (unsigned int fragment = 0; fragment < 2; fragment++) {
		struct dpmaif_bat_queue *queue = &device->bat[fragment];

		if (queue->buffers) {
			for (unsigned int index = 0; index < PECM30_DPMAIF_BAT_ENTRIES; index++) {
				struct dpmaif_buffer *buffer = queue->buffers[index];

				if (!buffer)
					continue;
				if (buffer->data)
					dma_unmap_single(dma_device, buffer->address, queue->size, DMA_FROM_DEVICE);
				kfree(buffer->allocation);
				kfree(buffer);
			}
		}
		kvfree(queue->buffers);
		if (queue->ring)
			dma_free_coherent(dma_device, PECM30_DPMAIF_BAT_ENTRIES * sizeof(*queue->ring),
				queue->ring, queue->address);
	}
	for (unsigned int number = 0; number < 4; number++) {
		struct dpmaif_tx_queue *queue = &device->tx[number];

		if (queue->slots) {
			for (unsigned int index = 0; index < PECM30_DPMAIF_DRB_ENTRIES; index++) {
				struct dpmaif_tx_slot *slot = &queue->slots[index];

				if (!slot->packet)
					continue;
				dma_unmap_single(dma_device, slot->address, slot->length, DMA_TO_DEVICE);
				dev_kfree_skb(slot->packet);
			}
		}
		kvfree(queue->slots);
		if (queue->ring)
			dma_free_coherent(dma_device, PECM30_DPMAIF_DRB_ENTRIES * sizeof(*queue->ring),
				queue->ring, queue->address);
	}
	if (device->pit)
		dma_free_coherent(dma_device, PECM30_DPMAIF_PIT_ENTRIES * sizeof(*device->pit),
			device->pit, device->pit_address);
}

static int dpmaif_allocate_rings(struct dpmaif_device *device)
{
	struct device *dma_device = &device->platform->dev;

	for (unsigned int fragment = 0; fragment < 2; fragment++) {
		struct dpmaif_bat_queue *queue = &device->bat[fragment];

		queue->size = fragment ? PECM30_DPMAIF_FRAGMENT_BUFFER_SIZE : PECM30_DPMAIF_PACKET_BUFFER_SIZE;
		queue->write_index = PECM30_DPMAIF_BAT_ENTRIES - 1;
		queue->buffers = kvcalloc(PECM30_DPMAIF_BAT_ENTRIES, sizeof(*queue->buffers), GFP_KERNEL);
		queue->ring = dma_alloc_coherent(dma_device, PECM30_DPMAIF_BAT_ENTRIES * sizeof(*queue->ring),
			&queue->address, GFP_KERNEL);
		if (!queue->buffers || !queue->ring)
			return -ENOMEM;
		memset(queue->ring, 0, PECM30_DPMAIF_BAT_ENTRIES * sizeof(*queue->ring));
		for (unsigned int index = 0; index < PECM30_DPMAIF_BAT_ENTRIES - 1; index++) {
			struct dpmaif_buffer *buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
			void *data;

			if (!buffer)
				return -ENOMEM;
			queue->buffers[index] = buffer;
			buffer->allocation = kmalloc(queue->size + 63, GFP_KERNEL);
			if (!buffer->allocation)
				return -ENOMEM;
			data = PTR_ALIGN(buffer->allocation, 64);
			buffer->address = dma_map_single(dma_device, data, queue->size, DMA_FROM_DEVICE);
			if (dma_mapping_error(dma_device, buffer->address))
				return -EIO;
			buffer->data = data;
			if (pecm30_dpmaif_encode_bat(&queue->ring[index], buffer->address, queue->size))
				return -ERANGE;
		}
	}
	device->pit = dma_alloc_coherent(dma_device, PECM30_DPMAIF_PIT_ENTRIES * sizeof(*device->pit),
		&device->pit_address, GFP_KERNEL);
	if (!device->pit)
		return -ENOMEM;
	memset(device->pit, 0, PECM30_DPMAIF_PIT_ENTRIES * sizeof(*device->pit));
	for (unsigned int index = 0; index < PECM30_DPMAIF_PIT_ENTRIES; index++)
		device->pit[index].word[3] = cpu_to_le32(0xffff);
	for (unsigned int number = 0; number < 4; number++) {
		struct dpmaif_tx_queue *queue = &device->tx[number];

		queue->ring = dma_alloc_coherent(dma_device, PECM30_DPMAIF_DRB_ENTRIES * sizeof(*queue->ring),
			&queue->address, GFP_KERNEL);
		queue->slots = kvcalloc(PECM30_DPMAIF_DRB_ENTRIES, sizeof(*queue->slots), GFP_KERNEL);
		if (!queue->ring || !queue->slots)
			return -ENOMEM;
		memset(queue->ring, 0, PECM30_DPMAIF_DRB_ENTRIES * sizeof(*queue->ring));
	}
	dma_wmb();
	return 0;
}

static int dpmaif_probe_device(struct platform_device *platform)
{
	struct dpmaif_device *device = *(struct dpmaif_device **)dev_get_platdata(&platform->dev);
	struct of_phandle_args clock_spec = { .args_count = 1 };
	const unsigned int clock_ids[] = { CLK_INFRA_DPMAIF_MAIN, CLK_INFRA_CLDMA_BCLK };
	struct device_node *provider;
	int result;

	platform_set_drvdata(platform, device);
	device->platform = platform;
	result = dma_set_mask_and_coherent(&platform->dev, DMA_BIT_MASK(40));
	if (result)
		return result;
	device->hw.ao = devm_platform_ioremap_resource(platform, 0);
	device->hw.pd = devm_platform_ioremap_resource(platform, 1);
	device->hw.md_misc = devm_platform_ioremap_resource(platform, 2);
	device->hw.infra = devm_ioremap(&platform->dev, 0x10001000, 0x1000);
	device->hw.infra_mem = devm_ioremap(&platform->dev, 0x10002000, 0x1000);
	if (IS_ERR(device->hw.ao) || IS_ERR(device->hw.pd) || IS_ERR(device->hw.md_misc) ||
	    !device->hw.infra || !device->hw.infra_mem)
		return -ENXIO;
	provider = of_find_compatible_node(NULL, NULL, "mediatek,mt6853-infracfg");
	if (!provider)
		return -ENODEV;
	clock_spec.np = provider;
	for (unsigned int index = 0; index < ARRAY_SIZE(clock_ids); index++) {
		clock_spec.args[0] = clock_ids[index];
		device->clocks[index] = of_clk_get_from_provider(&clock_spec);
		if (IS_ERR(device->clocks[index])) {
			result = PTR_ERR(device->clocks[index]);
			device->clocks[index] = NULL;
			goto clocks;
		}
		result = clk_prepare_enable(device->clocks[index]);
		if (result) {
			clk_put(device->clocks[index]);
			device->clocks[index] = NULL;
			goto clocks;
		}
	}
	result = dpmaif_allocate_rings(device);
	if (result)
		goto rings;
	device->irq = platform_get_irq(platform, 0);
	if (device->irq < 0) {
		result = device->irq;
		goto rings;
	}
	result = devm_request_irq(&platform->dev, device->irq, dpmaif_interrupt,
		IRQF_NO_AUTOEN, "pecm30-dpmaif", device);
	if (result)
		goto rings;
	device->netdev = alloc_netdev(sizeof(struct dpmaif_device *), "ccmni%d",
		NET_NAME_UNKNOWN, dpmaif_netdev_setup);
	if (!device->netdev) {
		result = -ENOMEM;
		goto rings;
	}
	snprintf(device->netdev->name, IFNAMSIZ, "ccmni%u", netif);
	*(struct dpmaif_device **)netdev_priv(device->netdev) = device;
	SET_NETDEV_DEV(device->netdev, &platform->dev);
	if (device->ims_net) {
		dev_net_set(device->netdev, device->ims_net);
		device->netdev->netns_immutable = true;
	}
	netif_carrier_off(device->netdev);
	result = register_netdev(device->netdev);
	if (result) {
		free_netdev(device->netdev);
		device->netdev = NULL;
		goto rings;
	}
	of_node_put(provider);
	dev_info(&platform->dev,
		"MT6297 rings allocated; %s registered DOWN, DMA not started; PIT=%pad BAT=%pad coherent=40-bit\n",
		device->netdev->name, &device->pit_address, &device->bat[0].address);
	return 0;
rings:
	dpmaif_free_rings(device);
clocks:
	of_node_put(provider);
	for (unsigned int index = 0; index < ARRAY_SIZE(device->clocks); index++) {
		if (device->clocks[index]) {
			clk_disable_unprepare(device->clocks[index]);
			clk_put(device->clocks[index]);
			device->clocks[index] = NULL;
		}
	}
	return result;
}

static void dpmaif_remove_device(struct platform_device *platform)
{
	struct dpmaif_device *device = platform_get_drvdata(platform);

	cancel_delayed_work_sync(&device->service);
	unregister_netdev(device->netdev);
	free_netdev(device->netdev);
	dpmaif_free_rings(device);
	for (unsigned int index = 0; index < ARRAY_SIZE(device->clocks); index++) {
		if (!device->clocks_stopped)
			clk_disable_unprepare(device->clocks[index]);
		clk_put(device->clocks[index]);
	}
}

static int dpmaif_suspend(struct device *device)
{
	struct dpmaif_device *context = dev_get_drvdata(device);

	return READ_ONCE(context->hardware_touched) ? -EBUSY : 0;
}

static const struct dev_pm_ops dpmaif_pm = {
	.suspend = dpmaif_suspend,
};

static struct platform_driver dpmaif_driver = {
	.probe = dpmaif_probe_device,
	.remove = dpmaif_remove_device,
	.driver = {
		.name = "pecm30-dpmaif",
		.pm = &dpmaif_pm,
		.suppress_bind_attrs = true,
	},
};

static int __init dpmaif_init(void)
{
	struct device_node *interrupt_controller;
	struct irq_fwspec specification = { .param_count = 3, .param = {0, 209, IRQ_TYPE_LEVEL_HIGH} };
	struct resource resources[] = {
		DEFINE_RES_MEM(0x10014000, 0x1000),
		DEFINE_RES_MEM(0x1022d000, 0x1000),
		DEFINE_RES_MEM(0x1022c000, 0x1000),
		DEFINE_RES_IRQ(0),
	};
	struct platform_device_info info = {
		.name = "pecm30-dpmaif",
		.id = PLATFORM_DEVID_NONE,
		.res = resources,
		.num_res = ARRAY_SIZE(resources),
		.dma_mask = DMA_BIT_MASK(40),
	};
	struct platform_device *platform;
	struct dpmaif_device *device;
	__be32 address;
	int result;

	if (netif > 20 || !of_machine_is_compatible("oppo,pecm30"))
		return -EINVAL;
	if (ims_slaac && !ims_only)
		return -EINVAL;
	if (ims_only && (netif || probe_source || probe_target || !current->nsproxy ||
			net_eq(current->nsproxy->net_ns, &init_net)))
		return -EPERM;
	device = kzalloc(sizeof(*device), GFP_KERNEL);
	if (!device)
		return -ENOMEM;
	if (ims_only)
		device->ims_net = get_net(current->nsproxy->net_ns);
	mutex_init(&device->lock);
	spin_lock_init(&device->guard_lock);
	skb_queue_head_init(&device->pending);
	INIT_DELAYED_WORK(&device->service, dpmaif_service);
	device->parent = bus_find_device_by_name(&platform_bus_type, NULL, "pecm30-modem");
	if (!device->parent || !device->parent->driver) {
		result = -ENODEV;
		goto parent;
	}
	device->parent_owner = device->parent->driver->owner;
	if (!try_module_get(device->parent_owner)) {
		result = -ENODEV;
		goto parent;
	}
	device->guard.source = probe_source;
	if (probe_target) {
		if (!in4_pton(probe_target, -1, (u8 *)&address, -1, NULL)) {
			result = -EINVAL;
			goto owner;
		}
		device->guard.target = be32_to_cpu(address);
	}
	interrupt_controller = of_find_compatible_node(NULL, NULL, "arm,gic-v3");
	if (!interrupt_controller) {
		result = -ENODEV;
		goto owner;
	}
	specification.fwnode = of_fwnode_handle(interrupt_controller);
	device->irq = irq_create_fwspec_mapping(&specification);
	of_node_put(interrupt_controller);
	if (device->irq <= 0) {
		result = -ENXIO;
		goto owner;
	}
	resources[3].start = device->irq;
	resources[3].end = device->irq;
	info.parent = device->parent;
	info.data = &device;
	info.size_data = sizeof(device);
	result = platform_driver_register(&dpmaif_driver);
	if (result)
		goto owner;
	platform = platform_device_register_full(&info);
	if (IS_ERR(platform)) {
		result = PTR_ERR(platform);
		goto driver;
	}
	if (!platform->dev.driver) {
		result = -ENODEV;
		platform_device_unregister(platform);
		goto driver;
	}
	WRITE_ONCE(dpmaif, device);
	return 0;
driver:
	platform_driver_unregister(&dpmaif_driver);
owner:
	module_put(device->parent_owner);
parent:
	put_device(device->parent);
	if (device->ims_net)
		put_net(device->ims_net);
	kfree(device);
	return result;
}

static void __exit dpmaif_exit(void)
{
	struct dpmaif_device *device;

	mutex_lock(&control_lock);
	device = dpmaif;
	WRITE_ONCE(dpmaif, NULL);
	platform_device_unregister(device->platform);
	platform_driver_unregister(&dpmaif_driver);
	module_put(device->parent_owner);
	put_device(device->parent);
	if (device->ims_net)
		put_net(device->ims_net);
	kfree(device);
	mutex_unlock(&control_lock);
}

module_init(dpmaif_init);
module_exit(dpmaif_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("PECM30 MT6297 DPMAIF raw-IP bring-up with a bounded ICMP-only data gate");
