#ifndef PECM30_IMS_RA_PREFIX_H
#define PECM30_IMS_RA_PREFIX_H

struct pecm30_ims_prefix {
	u8 network[8];
	u32 preferred;
	u32 valid;
	u32 mtu;
};

static inline const char *pecm30_ims_prefix_rejection(const u8 *packet, u32 length,
						     struct pecm30_ims_prefix *output)
{
	static const u8 link_local[8] = { 0xfe, 0x80 };
	static const u8 empty[8];
	static const u8 local_iid[8] = { [7] = 1 };
	struct pecm30_ims_prefix result = { 0 };
	bool source_seen = false;
	u32 position;

	if (!output)
		return "output";
	*output = result;
	if (!packet || (length != 88 && length != 96 && length != 104))
		return "size";
	if (dpmaif_ims_classify(packet, length) != IMS_RX_RA_PREFIX64)
		return "class";
	if (memcmp(packet + 8, link_local, 8) || !memcmp(packet + 16, empty, 8) ||
	    !memcmp(packet + 16, local_iid, 8))
		return "source";
	for (position = 56; position < length; position += packet[position + 1] * 8) {
		const u8 *option = packet + position;

		if (option[0] == 3 && option[1] == 4 && !result.valid) {
			if (option[3] & 0x80)
				return "onlink";
			if (option[2] != 64 || option[3] != 0x40 ||
			    dpmaif_packet_u32(option + 12) || memcmp(option + 24, empty, 8))
				return "pio";
			result.valid = dpmaif_packet_u32(option + 4);
			result.preferred = dpmaif_packet_u32(option + 8);
			memcpy(result.network, option + 16, 8);
		} else if (option[0] == 1 && option[1] == 1 && !source_seen) {
			if ((option[2] & 1) || !memcmp(option + 2, empty, 6))
				return "sllao";
			source_seen = true;
		} else if (option[0] == 5 && option[1] == 1 && !result.mtu) {
			result.mtu = dpmaif_packet_u32(option + 4);
			if (dpmaif_packet_u16(option + 2) || result.mtu < 1280 || result.mtu > 1500)
				return "mtu";
		} else {
			return "option";
		}
	}
	if (!result.preferred || (result.valid == 0xffffffffU && result.preferred != result.valid))
		return "lifetime";
	*output = result;
	return NULL;
}

static inline bool pecm30_ims_prefix_read(const u8 *packet, u32 length,
					  struct pecm30_ims_prefix *output)
{
	return !pecm30_ims_prefix_rejection(packet, length, output);
}

#endif
