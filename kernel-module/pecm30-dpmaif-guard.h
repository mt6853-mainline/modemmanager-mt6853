#ifndef PECM30_DPMAIF_GUARD_H
#define PECM30_DPMAIF_GUARD_H

#define PECM30_DPMAIF_BYTE_BUDGET 65536U
#define PECM30_DPMAIF_PROBE_ID 6853U
#define PECM30_DPMAIF_PROBE_LENGTH 44U
#define PECM30_DPMAIF_PROBE_NS 10000000000ULL

struct pecm30_dpmaif_guard {
	u32 source;
	u32 target;
	u32 rx_bytes;
	u32 tx_bytes;
	u64 deadline;
	u8 tx_sequences;
	u8 rx_sequences;
	bool armed;
	bool used;
};

static inline u32 dpmaif_packet_u32(const u8 *bytes)
{
	return ((u32)bytes[0] << 24) | ((u32)bytes[1] << 16) |
		((u32)bytes[2] << 8) | bytes[3];
}

static inline u16 dpmaif_packet_u16(const u8 *bytes)
{
	return ((u16)bytes[0] << 8) | bytes[1];
}

static inline int dpmaif_probe_bind_source(struct pecm30_dpmaif_guard *guard, u32 source)
{
	if (!source || (source >> 24) == 0 || (source >> 24) == 127 ||
	    (source >> 24) >= 224 || (source >> 16) == 0xa9fe || source == guard->target)
		return -EINVAL;
	if (guard->used || guard->armed || (guard->source && guard->source != source))
		return -EBUSY;
	guard->source = source;
	return 0;
}

static inline int dpmaif_probe_arm(struct pecm30_dpmaif_guard *guard, u64 now)
{
	if (guard->used || !guard->source || !guard->target ||
	    guard->source == guard->target ||
	    guard->rx_bytes + guard->tx_bytes >= PECM30_DPMAIF_BYTE_BUDGET)
		return -EPERM;
	guard->used = true;
	guard->armed = true;
	guard->deadline = now + PECM30_DPMAIF_PROBE_NS;
	return 0;
}

static inline unsigned int dpmaif_probe_sequence(const struct pecm30_dpmaif_guard *guard,
						const u8 *packet, u32 length, bool reply)
{
	u16 sequence;
	u32 source = reply ? guard->target : guard->source;
	u32 target = reply ? guard->source : guard->target;

	if (length != PECM30_DPMAIF_PROBE_LENGTH || packet[0] != 0x45 ||
	    dpmaif_packet_u16(packet + 2) != length ||
	    (dpmaif_packet_u16(packet + 6) & 0xbfff) || packet[9] != 1 ||
	    dpmaif_packet_u32(packet + 12) != source ||
	    dpmaif_packet_u32(packet + 16) != target ||
	    packet[20] != (reply ? 0 : 8) || packet[21] != 0 ||
	    dpmaif_packet_u16(packet + 24) != PECM30_DPMAIF_PROBE_ID)
		return 0;
	sequence = dpmaif_packet_u16(packet + 26);
	return sequence >= 1 && sequence <= 3 ? sequence : 0;
}

static inline bool dpmaif_probe_tx(struct pecm30_dpmaif_guard *guard,
				   const u8 *packet, u32 length, u64 now)
{
	unsigned int sequence;
	u8 sequence_bit;

	if (!guard->armed || now >= guard->deadline ||
	    guard->rx_bytes + guard->tx_bytes >= PECM30_DPMAIF_BYTE_BUDGET)
		return false;
	sequence = dpmaif_probe_sequence(guard, packet, length, false);
	if (!sequence)
		return false;
	sequence_bit = 1U << (sequence - 1);
	if ((guard->tx_sequences & sequence_bit) ||
	    length > PECM30_DPMAIF_BYTE_BUDGET - guard->rx_bytes - guard->tx_bytes)
		return false;
	guard->tx_sequences |= sequence_bit;
	guard->tx_bytes += length;
	return true;
}

static inline bool dpmaif_probe_rx(struct pecm30_dpmaif_guard *guard,
				   const u8 *packet, u32 length, u64 now)
{
	unsigned int sequence;
	u8 sequence_bit;

	if (!guard->armed || now >= guard->deadline ||
	    guard->rx_bytes + guard->tx_bytes > PECM30_DPMAIF_BYTE_BUDGET)
		return false;
	sequence = dpmaif_probe_sequence(guard, packet, length, true);
	if (!sequence)
		return false;
	sequence_bit = 1U << (sequence - 1);
	if (!(guard->tx_sequences & sequence_bit) || (guard->rx_sequences & sequence_bit))
		return false;
	guard->rx_sequences |= sequence_bit;
	return true;
}

#endif
