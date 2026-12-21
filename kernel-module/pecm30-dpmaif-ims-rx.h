#ifndef PECM30_DPMAIF_IMS_RX_H
#define PECM30_DPMAIF_IMS_RX_H

enum dpmaif_ims_rx_class {
	IMS_RX_OTHER,
	IMS_RX_IPV6,
	IMS_RX_BAD_LENGTH,
	IMS_RX_BAD_RA_HEADER,
	IMS_RX_BAD_CHECKSUM,
	IMS_RX_BAD_OPTIONS,
	IMS_RX_RA,
	IMS_RX_RA_PREFIX64,
};

static inline bool dpmaif_ims_checksum(const u8 *data, u32 length)
{
	u32 sum = length - 40 + 58;
	u32 position;

	for (position = 8; position + 1 < length; position += 2)
		sum += dpmaif_packet_u16(data + position);
	if (position < length)
		sum += (u32)data[position] << 8;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return sum == 0xffff;
}

static inline enum dpmaif_ims_rx_class dpmaif_ims_classify(const u8 *data, u32 length)
{
	static const u8 all_nodes[16] = { 0xff, 2, [15] = 1 };
	static const u8 local[16] = { 0xfe, 0x80, [15] = 1 };
	u32 position;
	bool prefix = false;

	if (!length || (data[0] >> 4) != 6)
		return IMS_RX_OTHER;
	if (length < 40 || dpmaif_packet_u16(data + 4) != length - 40)
		return IMS_RX_BAD_LENGTH;
	if (data[6] != 58 || length == 40 || data[40] != 134)
		return IMS_RX_IPV6;
	if (length < 56 || data[7] != 255 || data[41] != 0 ||
	    (dpmaif_packet_u16(data + 8) & 0xffc0) != 0xfe80 ||
	    (memcmp(data + 24, all_nodes, 16) && memcmp(data + 24, local, 16)))
		return IMS_RX_BAD_RA_HEADER;
	if (!dpmaif_ims_checksum(data, length))
		return IMS_RX_BAD_CHECKSUM;
	for (position = 56; position < length; ) {
		const u8 *option = data + position;
		u32 size;

		if (length - position < 2 || !option[1])
			return IMS_RX_BAD_OPTIONS;
		size = option[1] * 8;
		if (size > length - position)
			return IMS_RX_BAD_OPTIONS;
		if (option[0] == 3) {
			u32 valid, preferred;

			if (size != 32 || option[2] > 128)
				return IMS_RX_BAD_OPTIONS;
			valid = dpmaif_packet_u32(option + 4);
			preferred = dpmaif_packet_u32(option + 8);
			if (preferred > valid)
				return IMS_RX_BAD_OPTIONS;
			if (preferred && option[2] == 64 && (option[3] & 0x40) &&
			    (option[16] & 0xe0) == 0x20)
				prefix = true;
		}
		position += size;
	}
	return prefix ? IMS_RX_RA_PREFIX64 : IMS_RX_RA;
}

#endif
