#ifndef PECM30_SPEECH_USIP_CORE_H
#define PECM30_SPEECH_USIP_CORE_H

#include "pecm30-speech-shm-core.h"

#define PECM30_SPEECH_USIP_SIZE 196608U
#define PECM30_SPEECH_USIP_PARAM_OFFSET 16384U
#define PECM30_SPEECH_USIP_PARAM_SIZE 180192U
#define PECM30_SPEECH_USIP_BLOB_SIZE 49152U

static inline int pecm30_usip_write(const struct pecm30_speech_shm_io *io,
				  uint32_t offset, const void *bytes, uint32_t length,
				  struct pecm30_speech_shm_result *result)
{
	int error;

	if (offset > PECM30_SPEECH_USIP_SIZE || length > PECM30_SPEECH_USIP_SIZE - offset)
		return -ERANGE;
	result->touched = true;
	error = io->write(io->context, offset, bytes, length);
	if (error)
		result->uncertain = true;
	return error;
}

static inline int pecm30_speech_usip_validate(const struct pecm30_speech_shm_io *io)
{
	uint8_t header[40], tail[32];
	int error;

	if (!pecm30_shm_io_valid(io))
		return -EINVAL;
	error = io->read(io->context, 3072, header, sizeof(header));
	if (error)
		return error;
	error = io->read(io->context, PECM30_SPEECH_USIP_SIZE - sizeof(tail), tail, sizeof(tail));
	if (error)
		return error;
	for (unsigned int index = 0; index < sizeof(tail); index++)
		if (header[index] != 0x0a || tail[index] != 0x0a)
			return -EBADMSG;
	if (pecm30_shm_get32(header + 32) != 3112 ||
	    pecm30_shm_get32(header + 36) != PECM30_SPEECH_USIP_PARAM_OFFSET)
		return -EBADMSG;
	return 0;
}

static inline int pecm30_speech_usip_format(const struct pecm30_speech_shm_io *io,
					  struct pecm30_speech_shm_result *result)
{
	uint8_t guard[32], offsets[8];
	int error;

	if (!pecm30_shm_io_valid(io) || !result)
		return -EINVAL;
	memset(result, 0, sizeof(*result));
	memset(guard, 0x0a, sizeof(guard));
	pecm30_shm_put32(offsets, 3112);
	pecm30_shm_put32(offsets + 4, PECM30_SPEECH_USIP_PARAM_OFFSET);
	error = pecm30_usip_write(io, 3072, guard, sizeof(guard), result);
	if (!error)
		error = pecm30_usip_write(io, 3104, offsets, sizeof(offsets), result);
	if (!error)
		error = pecm30_usip_write(io, PECM30_SPEECH_USIP_SIZE - sizeof(guard), guard, sizeof(guard), result);
	if (error)
		return error;
	io->finish_writes(io->context);
	return 0;
}

static inline int pecm30_speech_usip_params(const struct pecm30_speech_shm_io *io,
					  const void *parameters, uint32_t length, uint32_t cursor,
					  struct pecm30_speech_shm_result *result)
{
	uint32_t position;
	int error;

	if (!result)
		return -EINVAL;
	memset(result, 0, sizeof(*result));
	if (!parameters || length != PECM30_SPEECH_USIP_BLOB_SIZE)
		return -EMSGSIZE;
	if (cursor >= PECM30_SPEECH_USIP_PARAM_SIZE)
		return -ERANGE;
	error = pecm30_speech_usip_validate(io);
	if (error)
		return error;
	position = PECM30_SPEECH_USIP_PARAM_SIZE - cursor < length ? 0 : cursor;
	if (length > PECM30_SPEECH_USIP_PARAM_SIZE - position - 16)
		return -EAGAIN;
	for (uint32_t copied = 0; copied < length;) {
		uint32_t remaining = length - copied;
		uint32_t count = remaining < 128 ? remaining : 128;

		error = pecm30_usip_write(io, PECM30_SPEECH_USIP_PARAM_OFFSET + position + copied,
			(const uint8_t *)parameters + copied, count, result);
		if (error)
			return error;
		copied += count;
	}
	io->finish_writes(io->context);
	result->write_index = position;
	result->next_index = (position + length) % PECM30_SPEECH_USIP_PARAM_SIZE;
	return 0;
}

#endif
