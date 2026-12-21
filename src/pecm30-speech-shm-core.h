#ifndef PECM30_SPEECH_SHM_CORE_H
#define PECM30_SPEECH_SHM_CORE_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <errno.h>
#include <string.h>
#endif

#define PECM30_SPEECH_SHM_SIZE 53248U
#define PECM30_SPEECH_PARAM_OFFSET 128U
#define PECM30_SPEECH_PARAM_SIZE 12288U
#define PECM30_SPEECH_PARAM_MAX (PECM30_SPEECH_PARAM_SIZE - 16U)

struct pecm30_speech_shm_io {
	void *context;
	int (*read)(void *context, uint32_t offset, void *buffer, uint32_t length);
	int (*write)(void *context, uint32_t offset, const void *buffer, uint32_t length);
	void (*finish_writes)(void *context);
};

struct pecm30_speech_shm_header {
	uint32_t ap_flags;
	uint32_t md_flags;
	uint32_t param_read;
	uint32_t param_write;
};

struct pecm30_speech_shm_result {
	uint32_t write_index;
	uint32_t next_index;
	bool touched;
	bool published;
	bool uncertain;
};

static inline uint32_t pecm30_shm_get32(const uint8_t *bytes)
{
	return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
	       ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static inline void pecm30_shm_put32(uint8_t *bytes, uint32_t value)
{
	for (unsigned int index = 0; index < 4; index++)
		bytes[index] = (uint8_t)(value >> (index * 8));
}

static inline bool pecm30_shm_io_valid(const struct pecm30_speech_shm_io *io)
{
	return io && io->read && io->write && io->finish_writes;
}

static inline int pecm30_shm_write(const struct pecm30_speech_shm_io *io,
				 uint32_t offset, const void *bytes, uint32_t length,
				 struct pecm30_speech_shm_result *result)
{
	int error;

	if (offset > PECM30_SPEECH_SHM_SIZE || length > PECM30_SPEECH_SHM_SIZE - offset)
		return -ERANGE;
	result->touched = true;
	error = io->write(io->context, offset, bytes, length);
	if (error)
		result->uncertain = true;
	return error;
}

static inline int pecm30_shm_write32(const struct pecm30_speech_shm_io *io,
				   uint32_t offset, uint32_t value,
				   struct pecm30_speech_shm_result *result)
{
	uint8_t bytes[4];

	pecm30_shm_put32(bytes, value);
	return pecm30_shm_write(io, offset, bytes, sizeof(bytes), result);
}

static inline int pecm30_speech_shm_validate(const struct pecm30_speech_shm_io *io,
					    struct pecm30_speech_shm_header *header)
{
	static const uint32_t layout[][2] = {{40, 128}, {44, 12288}, {56, 12416},
		{60, 8192}, {72, 20608}, {76, 32608}, {124, 124}};
	uint8_t bytes[128], tail[32];
	struct pecm30_speech_shm_header decoded;
	int error;

	if (!pecm30_shm_io_valid(io) || !header)
		return -EINVAL;
	error = io->read(io->context, 0, bytes, sizeof(bytes));
	if (error)
		return error;
	error = io->read(io->context, PECM30_SPEECH_SHM_SIZE - sizeof(tail), tail, sizeof(tail));
	if (error)
		return error;
	for (unsigned int index = 0; index < sizeof(tail); index++)
		if (bytes[index] != 0x0a || tail[index] != 0x0a)
			return -EBADMSG;
	for (unsigned int index = 0; index < sizeof(layout) / sizeof(layout[0]); index++)
		if (pecm30_shm_get32(bytes + layout[index][0]) != layout[index][1])
			return -EBADMSG;
	for (unsigned int index = 0; index < 3; index++) {
		uint32_t region = 40 + index * 16;
		uint32_t size = pecm30_shm_get32(bytes + region + 4);

		if (pecm30_shm_get32(bytes + region + 8) >= size ||
		    pecm30_shm_get32(bytes + region + 12) >= size)
			return -EBADMSG;
	}
	decoded.ap_flags = pecm30_shm_get32(bytes + 32);
	decoded.md_flags = pecm30_shm_get32(bytes + 36);
	decoded.param_read = pecm30_shm_get32(bytes + 48);
	decoded.param_write = pecm30_shm_get32(bytes + 52);
	if (!(decoded.ap_flags & 1))
		return -ENODATA;
	*header = decoded;
	return 0;
}

static inline int pecm30_speech_shm_format(const struct pecm30_speech_shm_io *io,
					 struct pecm30_speech_shm_result *result)
{
	static const uint32_t layout[][2] = {{40, 128}, {44, 12288}, {56, 12416},
		{60, 8192}, {72, 20608}, {76, 32608}, {124, 124}};
	uint8_t bytes[128] = {0}, tail[32];
	int error;

	if (!pecm30_shm_io_valid(io) || !result)
		return -EINVAL;
	memset(result, 0, sizeof(*result));
	memset(bytes, 0x0a, 32);
	for (unsigned int index = 0; index < sizeof(layout) / sizeof(layout[0]); index++)
		pecm30_shm_put32(bytes + layout[index][0], layout[index][1]);
	error = pecm30_shm_write(io, 0, bytes, 120, result);
	if (error)
		return error;
	error = pecm30_shm_write(io, 122, bytes + 122, 6, result);
	if (error)
		return error;
	memset(bytes, 0, sizeof(bytes));
	for (uint32_t offset = 128; offset < PECM30_SPEECH_SHM_SIZE - sizeof(tail);) {
		uint32_t remaining = PECM30_SPEECH_SHM_SIZE - sizeof(tail) - offset;
		uint32_t length = remaining < sizeof(bytes) ? remaining : sizeof(bytes);

		error = pecm30_shm_write(io, offset, bytes, length, result);
		if (error)
			return error;
		offset += length;
	}
	memset(tail, 0x0a, sizeof(tail));
	error = pecm30_shm_write(io, PECM30_SPEECH_SHM_SIZE - sizeof(tail), tail, sizeof(tail), result);
	if (error)
		return error;
	io->finish_writes(io->context);
	error = pecm30_shm_write32(io, 32, 1, result);
	if (error)
		return error;
	result->published = true;
	io->finish_writes(io->context);
	return 0;
}

static inline int pecm30_speech_shm_params(const struct pecm30_speech_shm_io *io,
					 const void *parameters, uint32_t length, uint32_t expected_write,
					 struct pecm30_speech_shm_result *result)
{
	struct pecm30_speech_shm_header header;
	uint32_t used, first, available;
	uint8_t flags[4];
	int error;

	if (!result)
		return -EINVAL;
	memset(result, 0, sizeof(*result));
	if (!parameters || !length || length > PECM30_SPEECH_PARAM_MAX)
		return -EMSGSIZE;
	error = pecm30_speech_shm_validate(io, &header);
	if (error)
		return error;
	if (header.param_write != expected_write)
		return -ESTALE;
	if ((header.ap_flags | header.md_flags) & 2)
		return -EBUSY;
	used = header.param_write >= header.param_read ? header.param_write - header.param_read :
		PECM30_SPEECH_PARAM_SIZE - header.param_read + header.param_write;
	available = PECM30_SPEECH_PARAM_SIZE - used;
	if (available <= 16 || length > available - 16)
		return -EAGAIN;
	error = pecm30_shm_write32(io, 32, header.ap_flags | 2, result);
	if (error)
		return error;
	io->finish_writes(io->context);
	error = io->read(io->context, 36, flags, sizeof(flags));
	if (error) {
		result->uncertain = true;
		return error;
	}
	if (pecm30_shm_get32(flags) & 2) {
		error = pecm30_shm_write32(io, 32, header.ap_flags, result);
		if (error)
			return error;
		io->finish_writes(io->context);
		return -EBUSY;
	}
	first = PECM30_SPEECH_PARAM_SIZE - header.param_write;
	if (first > length)
		first = length;
	error = pecm30_shm_write(io, PECM30_SPEECH_PARAM_OFFSET + header.param_write, parameters, first, result);
	if (!error && first < length)
		error = pecm30_shm_write(io, PECM30_SPEECH_PARAM_OFFSET,
			(const uint8_t *)parameters + first, length - first, result);
	if (error)
		return error;
	io->finish_writes(io->context);
	result->write_index = header.param_write;
	result->next_index = (header.param_write + length) % PECM30_SPEECH_PARAM_SIZE;
	error = pecm30_shm_write32(io, 52, result->next_index, result);
	if (error)
		return error;
	result->published = true;
	io->finish_writes(io->context);
	error = pecm30_shm_write32(io, 32, header.ap_flags, result);
	if (error)
		return error;
	io->finish_writes(io->context);
	return 0;
}

static inline int pecm30_speech_shm_reset_indices(const struct pecm30_speech_shm_io *io,
						struct pecm30_speech_shm_result *result)
{
	static const uint32_t indices[] = {48, 52, 64, 68, 80, 84};
	struct pecm30_speech_shm_header header;
	uint8_t flags[4];
	int error;

	if (!result)
		return -EINVAL;
	memset(result, 0, sizeof(*result));
	error = pecm30_speech_shm_validate(io, &header);
	if (error)
		return error;
	if (header.ap_flags & 2)
		return -EBUSY;
	error = pecm30_shm_write32(io, 32, header.ap_flags | 2, result);
	if (error)
		return error;
	io->finish_writes(io->context);
	error = io->read(io->context, 36, flags, sizeof(flags));
	if (error) {
		result->uncertain = true;
		return error;
	}
	if (pecm30_shm_get32(flags) & 2) {
		error = pecm30_shm_write32(io, 32, header.ap_flags, result);
		if (error)
			return error;
		io->finish_writes(io->context);
		return -EBUSY;
	}
	for (unsigned int index = 0; index < sizeof(indices) / sizeof(indices[0]); index++) {
		error = pecm30_shm_write32(io, indices[index], 0, result);
		if (error)
			return error;
	}
	io->finish_writes(io->context);
	error = pecm30_shm_write32(io, 32, header.ap_flags, result);
	if (error)
		return error;
	io->finish_writes(io->context);
	return 0;
}

#endif
