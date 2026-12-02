/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Measure uninstrumented reference decode CPU and emit each channel's text. */
#include "morsedec.h"
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MD_DUMP_SCAN_FRAMES 4096

static sf_count_t last_nonzero_frame(SNDFILE *file, const SF_INFO *info,
				     int16_t *samples)
{
	sf_count_t end = info->frames;
	while (end > 0) {
		sf_count_t start =
		    end > MD_DUMP_SCAN_FRAMES ? end - MD_DUMP_SCAN_FRAMES : 0;
		if (sf_seek(file, start, SEEK_SET) < 0)
			return -1;
		sf_count_t count = sf_readf_short(file, samples, end - start);
		if (count != end - start)
			return -1;
		for (sf_count_t i = count; i > 0; i--)
			if (samples[i - 1])
				return start + i;
		end = start;
	}
	return 0;
}

static int dump_file(FILE *output, const char *path)
{
	SF_INFO info = {0};
	SNDFILE *file = sf_open(path, SFM_READ, &info);
	struct morsedec_config config;
	struct morsedec_geometry geometry;
	morsedec_decoder_t *decoder = NULL;
	int16_t *samples = NULL;
	sf_count_t remaining;
	clock_t cpu = 0;
	int ok = 0;
	if (!file || info.channels != 1 || info.samplerate <= 0)
		goto done;
	md_config_init(&config);
	config.sample_rate = (uint32_t)info.samplerate;
#ifdef MD_NO_THREAD_API
	decoder = md_new(&config);
#else
	decoder = md_new_with_threads(&config, 1);
#endif
	if (!decoder || !md_get_geometry(decoder, &geometry) ||
	    !geometry.hop_size)
		goto done;
	size_t sample_capacity = geometry.hop_size > MD_DUMP_SCAN_FRAMES
				     ? geometry.hop_size
				     : MD_DUMP_SCAN_FRAMES;
	samples = calloc(sample_capacity, sizeof(*samples));
	if (!samples)
		goto done;
	remaining = last_nonzero_frame(file, &info, samples);
	if (remaining < 0 || sf_seek(file, 0, SEEK_SET) < 0)
		goto done;
	while (remaining > 0) {
		sf_count_t request = remaining < (sf_count_t)geometry.hop_size
					 ? remaining
					 : (sf_count_t)geometry.hop_size;
		sf_count_t frames = sf_readf_short(file, samples, request);
		if (frames <= 0)
			goto done;
		clock_t start = clock();
		if (!md_process_s16(decoder, samples, (size_t)frames))
			goto done;
		cpu += clock() - start;
		remaining -= frames;
	}
	{
		clock_t start = clock();
		if (!md_flush(decoder))
			goto done;
		cpu += clock() - start;
	}
	for (size_t i = 0; i < md_get_channel_count(decoder); i++) {
		struct morsedec_channel channel;
		size_t required = 0;
		char *text;
		if (!md_get_channel(decoder, i, &channel) ||
		    !md_get_text(decoder, channel.id, NULL, 0, &required))
			goto done;
		text = malloc(required ? required : 1);
		if (!text || !md_get_text(decoder, channel.id, text, required,
					  &required)) {
			free(text);
			goto done;
		}
		if (fprintf(output, "%s\t%llu\t%.3f\t%s\n", path,
			    (unsigned long long)channel.id,
			    (double)cpu / CLOCKS_PER_SEC * 1e6,
			    text[0] ? text : "-") < 0) {
			free(text);
			goto done;
		}
		free(text);
	}
	ok = 1;
done:
	free(samples);
	md_delete(decoder);
	if (file && sf_close(file))
		ok = 0;
	return ok;
}

int main(int argc, char **argv)
{
	if (argc < 3)
		return 1;
	FILE *output = fopen(argv[1], "w");
	if (!output)
		return 1;
	if (fputs("path\tchannel\tdecode_cpu_us\ttext\n", output) < 0) {
		fclose(output);
		return 1;
	}
	for (int i = 2; i < argc; i++) {
		if (!dump_file(output, argv[i])) {
			fprintf(stderr, "Could not decode %s\n", argv[i]);
			fclose(output);
			return 1;
		}
	}
	return fclose(output) == 0 ? 0 : 1;
}
