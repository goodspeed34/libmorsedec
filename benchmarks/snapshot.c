/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hash public decoder snapshots after each streamed PCM chunk. */
#include "morsedec.h"
#include <inttypes.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t digest = UINT64_C(14695981039346656037);
static size_t snapshots;

static void hash_u64(uint64_t value)
{
	for (int i = 0; i < 8; i++) {
		digest ^= (uint8_t)value;
		digest *= UINT64_C(1099511628211);
		value >>= 8;
	}
}

static void hash_float(float value)
{
	uint32_t bits;
	memcpy(&bits, &value, sizeof(bits));
	for (int i = 0; i < 4; i++) {
		digest ^= (uint8_t)bits;
		digest *= UINT64_C(1099511628211);
		bits >>= 8;
	}
}

static int snapshot(const morsedec_decoder_t *decoder)
{
	size_t count = md_get_channel_count(decoder);
	hash_u64(md_get_frame_count(decoder));
	hash_u64((uint64_t)md_get_state(decoder));
	hash_float(md_get_frequency(decoder));
	hash_float(md_get_snr(decoder));
	hash_float(md_get_wpm(decoder));
	hash_u64(count);
	for (size_t i = 0; i < count; i++) {
		struct morsedec_channel channel;
		const struct morsedec_character *characters;
		size_t character_count;
		if (!md_get_channel(decoder, i, &channel) ||
		    !md_get_characters(decoder, channel.id, &characters,
				       &character_count))
			return 0;
		hash_u64(channel.id);
		hash_u64((uint64_t)channel.state);
		hash_float(channel.frequency);
		hash_float(channel.snr);
		hash_float(channel.wpm);
		hash_float(channel.key_probability);
		hash_float(channel.strength);
		hash_u64(channel.character_count);
		hash_u64(character_count);
		for (size_t j = 0; j < character_count; j++) {
			hash_u64(characters[j].character);
			hash_u64(characters[j].word_type);
			hash_u64(characters[j].ordinal);
			hash_u64(characters[j].low_snr);
			hash_float(characters[j].word_space_probability);
			hash_u64(characters[j].word_end);
		}
	}
	snapshots++;
	return 1;
}

static int process(morsedec_decoder_t *decoder, const int16_t *samples,
		   size_t count)
{
	return md_process_s16(decoder, samples, count) && snapshot(decoder);
}

int main(int argc, char **argv)
{
	SF_INFO info = {0};
	SNDFILE *file = NULL;
	morsedec_decoder_t *decoder = NULL;
	int16_t *buffer = NULL;
	int variable, status = 1;
	struct morsedec_config config;
	struct morsedec_geometry geometry;
	size_t capacity, chunk_index = 0;
	sf_count_t frames;

	if (argc != 3 ||
	    (strcmp(argv[2], "fixed") && strcmp(argv[2], "variable")))
		return 1;
	variable = !strcmp(argv[2], "variable");
	file = sf_open(argv[1], SFM_READ, &info);
	if (!file || info.channels != 1 || info.samplerate <= 0)
		goto done;
	md_config_init(&config);
	config.sample_rate = (uint32_t)info.samplerate;
	decoder = md_new_with_threads(&config, 1);
	if (!decoder || !md_get_geometry(decoder, &geometry))
		goto done;
	if (geometry.hop_size > (SIZE_MAX - 37) / 3)
		goto done;
	capacity = geometry.hop_size * 3 + 37;
	buffer = calloc(capacity, sizeof(*buffer));
	if (!buffer)
		goto done;
	while (1) {
		size_t chunk = variable
				   ? 1 + ((chunk_index * 217 + 46) % capacity)
				   : geometry.hop_size;
		frames = sf_readf_short(file, buffer, (sf_count_t)chunk);
		if (frames <= 0)
			break;
		if (!process(decoder, buffer, (size_t)frames))
			goto done;
		chunk_index++;
	}
	if (sf_error(file))
		goto done;
	memset(buffer, 0, capacity * sizeof(*buffer));
	for (sf_count_t remaining = (sf_count_t)4 * info.samplerate;
	     remaining;) {
		size_t chunk = variable
				   ? 1 + ((chunk_index * 217 + 46) % capacity)
				   : geometry.hop_size;
		size_t count =
		    remaining < (sf_count_t)chunk ? (size_t)remaining : chunk;
		if (!process(decoder, buffer, count))
			goto done;
		remaining -= (sf_count_t)count;
		chunk_index++;
	}
	if (!md_flush(decoder) || !snapshot(decoder))
		goto done;
	printf("{\"digest\":\"%016" PRIx64 "\",\"snapshots\":%zu,"
	       "\"frames\":%" PRIu64 "}\n",
	       digest, snapshots, md_get_frame_count(decoder));
	status = 0;
done:
	free(buffer);
	md_delete(decoder);
	if (file && sf_close(file))
		return 1;
	return status;
}
