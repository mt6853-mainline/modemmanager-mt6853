#ifndef PECM30_IMS_RA_SLOT_H
#define PECM30_IMS_RA_SLOT_H

struct pecm30_ims_ra_slot {
	struct pecm30_ims_prefix prefix;
	u64 received;
	u64 delivered;
	u64 renewal;
	u32 generation;
	u32 length;
	u32 wire_length;
	bool offered;
	bool released;
	bool invalid;
	u8 data[104];
};

static inline const char *pecm30_ims_ra_capture(struct pecm30_ims_ra_slot *slot,
		const u8 *data, u32 length, u32 generation, u64 now)
{
	struct pecm30_ims_prefix prefix;
	const char *reason;

	if (!generation || !now || slot->invalid)
		return "closed";
	if (length < 41 || (data[0] >> 4) != 6 || data[6] != 58 || data[40] != 134)
		return "other";
	reason = length > sizeof(slot->data) ? "size" :
		pecm30_ims_prefix_rejection(data, length, &prefix);
	if (!reason && prefix.preferred < 10)
		reason = "lifetime";
	if (!reason && slot->wire_length &&
	    (generation != slot->generation || length != slot->wire_length ||
	     now < slot->received || memcmp(slot->data, data, length)))
		reason = "changed";
	if (reason) {
		memset(slot, 0, sizeof(*slot));
		slot->invalid = true;
		return reason;
	}
	if (slot->wire_length) {
		if (!slot->released && !slot->offered && slot->length &&
		    now - slot->received < 3000000000ULL)
			slot->received = now;
		if (slot->released && prefix.preferred != 0xffffffffU && !slot->renewal && now >= slot->delivered &&
		    now - slot->delivered >= 3000000000ULL) {
			slot->renewal = now;
			return "renew";
		}
		return "duplicate";
	}
	slot->generation = generation;
	slot->received = now;
	slot->length = length;
	slot->wire_length = length;
	slot->prefix = prefix;
	memcpy(slot->data, data, length);
	if (length == 104)
		return "ready-both";
	if (length == 96)
		return prefix.mtu ? "ready-mtu" : "ready-sllao";
	return "ready-pio";
}

static inline bool pecm30_ims_ra_current(struct pecm30_ims_ra_slot *slot,
					 u32 generation, u64 now)
{
	if (slot->invalid || !generation || slot->generation != generation ||
	    !slot->received || now < slot->received ||
	    (slot->renewal && (now < slot->renewal || now - slot->renewal >= 3000000000ULL)) ||
	    now - slot->received >= (slot->released ?
		(u64)slot->prefix.preferred * 1000000000ULL : 3000000000ULL)) {
		memset(slot, 0, sizeof(*slot));
		slot->invalid = true;
		return false;
	}
	return true;
}

#endif
