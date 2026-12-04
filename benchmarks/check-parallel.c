/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Deterministic worker scheduling, lifecycle and public snapshot checks. */
#include "internal.h"
#include <assert.h>
#include <stdio.h>
#include <fenv.h>
#ifdef MD_PARALLEL
#include <pthread.h>
#endif

#ifdef MD_WRAP_THREADS
static int create_fail_after = -1;
static int calloc_fail_after = -1;
int __real_pthread_create(pthread_t *, const pthread_attr_t *,
			  void *(*)(void *), void *);
void *__real_calloc(size_t, size_t);

int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *a,
			  void *(*entry)(void *), void *arg)
{
	if (create_fail_after == 0) {
		create_fail_after = -1;
		return EAGAIN;
	}
	if (create_fail_after > 0)
		create_fail_after--;
	return __real_pthread_create(t, a, entry, arg);
}

void *__wrap_calloc(size_t n, size_t size)
{
	if (calloc_fail_after == 0) {
		calloc_fail_after = -1;
		errno = ENOMEM;
		return NULL;
	}
	if (calloc_fail_after > 0)
		calloc_fail_after--;
	return __real_calloc(n, size);
}
#endif

static void band_arithmetic_case(void)
{
	enum { BINS = 133 };
	const float inputs[] = {0,	-1,   NAN, INFINITY, 1e-13f, 1e-12f,
				1e-10f, 0.5f, 1,   1024,     FLT_MAX};
	float spectrum[BINS], smooth[BINS] = {0}, ratio[BINS] = {0};
	struct morsedec_config config;
	md_config_init(&config);
	config.sample_rate = 8000;
	config.max_frequency = 1240;
	morsedec_decoder_t *d = md_new_with_threads(&config, 1);
	assert(d && d->bins == BINS);
	float decay = powf(0.97f, d->tick_scale);
	float peak_decay = powf(0.8f, d->tick_scale);

	for (int frame = 0; frame < 20; frame++) {
		for (int i = 0; i < BINS; i++) {
			float s = inputs[(i + frame) %
					 (sizeof(inputs) / sizeof(*inputs))];
			spectrum[i] = s;
			smooth[i] = md_finite(s) && s >= 1e-12f
					? decay * smooth[i] + (1 - decay) * s
					: 0;
		}
		for (int i = 10; i < BINS - 10; i++) {
			float den = md_max(smooth[i - 5], smooth[i + 5]);
			ratio[i] =
			    den > 0 ? md_min(1e20f, peak_decay * ratio[i] +
							(1 - peak_decay) * 2 *
							    smooth[i] / den)
				    : 0;
		}
		assert(md_process_spectrum(d, spectrum, BINS));
		assert(!memcmp(d->smooth, smooth, sizeof(smooth)));
		assert(!memcmp(d->ratio, ratio, sizeof(ratio)));
	}
	md_delete(d);
}

static void compare(const morsedec_decoder_t *a, const morsedec_decoder_t *b)
{
	assert(md_get_frame_count(a) == md_get_frame_count(b));
	assert(md_get_channel_count(a) == md_get_channel_count(b));
	assert(md_get_state(a) == md_get_state(b));
	assert(md_get_frequency(a) == md_get_frequency(b));
	assert(md_get_snr(a) == md_get_snr(b));
	assert(md_get_wpm(a) == md_get_wpm(b));
	for (size_t i = 0; i < md_get_channel_count(a); i++) {
		struct morsedec_channel x, y;
		const struct morsedec_character *cx, *cy;
		char tx[1501], ty[1501];
		size_t nx, ny, rx, ry;

		assert(md_get_channel(a, i, &x));
		assert(md_get_channel(b, i, &y));
		assert(x.id == y.id && x.state == y.state);
		assert(x.frequency == y.frequency && x.snr == y.snr);
		assert(x.wpm == y.wpm &&
		       x.key_probability == y.key_probability);
		assert(x.strength == y.strength);
		assert(x.character_count == y.character_count);
		assert(a->order[i]->next_frame == b->order[i]->next_frame);
		assert(a->order[i]->stats.learning ==
		       b->order[i]->stats.learning);
		assert(md_get_characters(a, x.id, &cx, &nx));
		assert(md_get_characters(b, y.id, &cy, &ny));
		assert(nx == ny);
		for (size_t j = 0; j < nx; j++) {
			assert(cx[j].character == cy[j].character);
			assert(cx[j].word_type == cy[j].word_type);
			assert(cx[j].ordinal == cy[j].ordinal);
			assert(cx[j].low_snr == cy[j].low_snr);
			assert(cx[j].word_space_probability ==
			       cy[j].word_space_probability);
			assert(cx[j].word_end == cy[j].word_end);
		}
		assert(md_get_text(a, x.id, tx, sizeof(tx), &rx));
		assert(md_get_text(b, y.id, ty, sizeof(ty), &ry));
		assert(rx == ry && !strcmp(tx, ty));
	}
}

static int history_equal(const morsedec_decoder_t *a,
			 const morsedec_decoder_t *b)
{
	if (a->history_size != b->history_size || a->bins != b->bins)
		return 0;
	for (int row = 0; row < a->history_size; row++)
		for (int bin = 0; bin < a->bins; bin++) {
			float x = a->history_silent[row]
				      ? 0
				      : a->history[(size_t)row * a->bins + bin];
			float y = b->history_silent[row]
				      ? 0
				      : b->history[(size_t)row * b->bins + bin];
			if (x != y)
				return 0;
		}
	return 1;
}

static void idle_chunk_case(int iq)
{
	struct morsedec_config config;
	md_config_init(&config);
	config.sample_rate = 8000;
	morsedec_decoder_t *a = iq ? md_new_iq_with_threads(&config, 1)
				   : md_new_with_threads(&config, 1);
	morsedec_decoder_t *b = iq ? md_new_iq_with_threads(&config, 1)
				   : md_new_with_threads(&config, 1);
	assert(a && b);
	size_t n = a->geometry.fft_size, hop = a->geometry.hop_size;
	size_t values = (size_t)a->history_size * a->bins;
	size_t lengths[] = {3 * hop + 11,
			    ((size_t)a->history_size + 5) * hop + 7};
	int16_t *s16 = calloc(lengths[1], sizeof(*s16));
	float *samples = calloc(2 * lengths[1], sizeof(*samples));
	assert(s16 && samples);
	for (size_t i = 0; i < values; i++)
		a->history[i] = b->history[i] = .5f;
	a->frames = b->frames = (uint64_t)a->history_size - 2;
	a->sample_pos = b->sample_pos = n - 1;
	a->hop_fill = b->hop_fill = hop - 7;
	a->audio[n - 1] = b->audio[n - 1] = -0.0f;
	a->noise = b->noise = 1;

	for (size_t j = 0; j < sizeof(lengths) / sizeof(*lengths); j++) {
		size_t count = lengths[j];
		assert(iq ? md_process_iq(a, samples, count)
			  : md_process_s16(a, s16, count));
		while (count) {
			size_t span = count < hop ? count : hop;
			assert(iq ? md_process_iq(b, samples, span)
				  : md_process_s16(b, s16, span));
			count -= span;
		}
		compare(a, b);
		assert(a->noise == b->noise && a->sample_pos == b->sample_pos &&
		       a->hop_fill == b->hop_fill);
		assert(!memcmp(a->audio, b->audio, n * sizeof(*a->audio)));
		assert(history_equal(a, b));
	}
	if (iq) {
		const float mixed[] = {NAN, INFINITY, -INFINITY, -0.0f,
				       -2,  1,	      -1,	 2,
				       0,   .25f,     -.5f,	 0};
		size_t pairs = sizeof(mixed) / sizeof(*mixed) / 2;
		assert(md_process_iq(a, mixed, pairs));
		for (size_t i = 0; i < pairs; i++)
			assert(md_process_iq(b, mixed + 2 * i, 1));
		assert(a->silent_samples == b->silent_samples);
		assert(!memcmp(a->audio, b->audio, n * sizeof(*a->audio)));
		assert(!memcmp(a->quadrature, b->quadrature,
			       n * sizeof(*a->quadrature)));
	}
	free(samples);
	free(s16);
	md_delete(a);
	md_delete(b);
}

static void idle_spectrum_case(void)
{
	struct morsedec_config config;
	float power[512] = {0};
	md_config_init(&config);
	config.sample_rate = 8000;
	morsedec_decoder_t *a = md_new_with_threads(&config, 1);
	morsedec_decoder_t *b = md_new_with_threads(&config, 1);
	assert(a && b && a->bins <= (int)(sizeof(power) / sizeof(*power)));
	size_t history = (size_t)a->history_size * a->bins;
	for (size_t i = 0; i < history; i++)
		a->history[i] = b->history[i] = .5f;
	a->frames = b->frames = (uint64_t)a->history_size - 2;
	a->noise = b->noise = 1;
	for (int frame = 0; frame < 2 * a->history_size + a->merge_period;
	     frame++) {
		assert(md_process_spectrum(a, power, (size_t)a->bins));
		md_band_frame(b, b->power);
		assert(a->frames == b->frames && a->noise == b->noise);
		assert(history_equal(a, b));
		assert(!memcmp(a->power, b->power,
			       (size_t)a->bins * sizeof(*a->power)));
		assert(!memcmp(a->smooth, b->smooth,
			       (size_t)a->bins * sizeof(*a->smooth)));
		assert(!memcmp(a->ratio, b->ratio,
			       (size_t)a->bins * sizeof(*a->ratio)));
		assert(!memcmp(a->peaks, b->peaks, (size_t)a->bins));
	}
	md_delete(a);
	md_delete(b);
}

static void silent_spectrum_channel_case(void)
{
	struct morsedec_config config;
	float power[512] = {0};
	md_config_init(&config);
	config.sample_rate = 8000;
	config.max_channels = 1;
	morsedec_decoder_t *a = md_new_with_threads(&config, 1);
	morsedec_decoder_t *b = md_new_with_threads(&config, 1);
	assert(a && b && md_channel_new(a, 40) && md_channel_new(b, 40));
	for (int frame = 0; frame < 400; frame++) {
		assert(md_process_spectrum(a, power, (size_t)a->bins));
		md_band_frame(b, b->power);
		compare(a, b);
		assert(a->noise == b->noise);
		assert(history_equal(a, b));
		assert(!memcmp(a->smooth, b->smooth,
			       (size_t)a->bins * sizeof(*a->smooth)));
		assert(!memcmp(a->ratio, b->ratio,
			       (size_t)a->bins * sizeof(*a->ratio)));
	}
	md_delete(a);
	md_delete(b);
}

static void lifecycle_case(size_t threads)
{
	struct morsedec_config config;
	morsedec_decoder_t *a, *b;
	float power[512];
	uint64_t retired;
	const struct morsedec_character *chars;
	size_t count;

	md_config_init(&config);
	config.sample_rate = 8000;
	config.max_frequency = 3800;
	config.max_channels = 8;
	a = md_new_with_threads(&config, 1);
	b = md_new_with_threads(&config, threads);
	assert(a && b);
	for (int i = 0; i < 8; i++) {
		/* Seed adjacent untrained channels to exercise the merge
		 * boundary. */
		int bin = i == 1 ? 25 : 24 + 50 * i;
		assert(md_channel_new(a, bin) && md_channel_new(b, bin));
	}
	a->current = &a->channels[0];
	b->current = &b->channels[0];
	a->current->pinned = b->current->pinned = 1;
	a->frames = b->frames = 31;
	retired = a->channels[1].id;
	for (int i = 0; i < a->bins; i++)
		power[i] = .01f;
	assert(md_process_spectrum(a, power, (size_t)a->bins));
	assert(md_process_spectrum(b, power, (size_t)b->bins));
	compare(a, b);
	assert(a->count == 7 && !a->channels[1].used);
	assert(!md_get_characters(a, retired, &chars, &count) &&
	       errno == ENOENT);
	assert(!md_get_characters(b, retired, &chars, &count) &&
	       errno == ENOENT);
	assert(md_channel_new(a, 74) == &a->channels[1]);
	assert(md_channel_new(b, 74) == &b->channels[1]);
	assert(a->channels[1].id > retired);
	for (int i = 0; i < 40; i++) {
		assert(md_process_spectrum(a, power, (size_t)a->bins));
		assert(md_process_spectrum(b, power, (size_t)b->bins));
		compare(a, b);
	}
	md_delete(a);
	md_delete(b);
}

static void spectrum_case(size_t threads)
{
	struct morsedec_config config;
	morsedec_decoder_t *a, *b;
	float power[512];
	size_t peak = 0, characters = 0;
	md_config_init(&config);
	config.sample_rate = 8000;
	config.max_frequency = 3800;
	config.max_channels = 8;
	a = md_new_with_threads(&config, 1);
	b = md_new_with_threads(&config, threads);
	assert(a && b);
	assert(md_get_thread_count(a) == 1);
	if (threads)
		assert(md_get_thread_count(b) == threads);
	assert(md_get_thread_count(b) >= 1 && md_get_thread_count(b) <= 8);
	for (int pass = 0; pass < 2; pass++) {
		for (int frame = 0; frame < 2400; frame++) {
			/* Workers must follow a rounding mode changed after
			 * construction. */
			assert(!fesetround(frame >= 500 && frame < 750
					       ? FE_DOWNWARD
					       : FE_TONEAREST));
			for (int j = 0; j < a->bins; j++)
				power[j] = .01f;
			/* Acquire/replay, drop every carrier, then reuse slots.
			 */
			for (int k = 0;
			     k < 8 && (frame < 1100 || frame >= 2200); k++) {
				int bin = 24 + k * 50;
				int mark = (frame + 11 * k) % 90 < 45;
				power[bin] = mark ? 100 : .01f;
				power[bin - 1] = power[bin + 1] =
				    mark ? 8 : .01f;
			}
			if (frame == 50) {
				assert(!md_process_spectrum(
					   a, power, (size_t)a->bins - 1) &&
				       errno == EINVAL);
				assert(!md_process_spectrum(
					   b, power, (size_t)b->bins - 1) &&
				       errno == EINVAL);
				power[0] = NAN;
				power[1] = INFINITY;
			}
			if (frame == 600) {
				assert(md_pin_frequency(
				    a, a->geometry.first_frequency +
					   74 * a->geometry.bin_spacing));
				assert(md_pin_frequency(
				    b, b->geometry.first_frequency +
					   74 * b->geometry.bin_spacing));
			}
			if (frame == 900) {
				assert(md_unpin_frequency(a));
				assert(md_unpin_frequency(b));
			}
			if (frame == 1500) {
				assert(md_pin_frequency(
				    a, a->geometry.first_frequency +
					   74 * a->geometry.bin_spacing));
				assert(md_pin_frequency(
				    b, b->geometry.first_frequency +
					   74 * b->geometry.bin_spacing));
			}
			assert(md_process_spectrum(a, power, (size_t)a->bins));
			assert(md_process_spectrum(b, power, (size_t)b->bins));
			compare(a, b);
			if (b->count > peak)
				peak = b->count;
			for (size_t i = 0; i < b->count; i++)
				characters += b->order[i]->message.count;
		}
		assert(peak == 8 && characters);
		assert(md_flush(a) && md_flush(b));
		compare(a, b);
		assert(md_flush(a) && md_flush(b));
		compare(a, b);
		assert(md_reset(a) && md_reset(b));
		compare(a, b);
	}
	md_delete(a);
	md_delete(b);
}

#ifdef MD_PARALLEL
static void auto_scale_case(size_t channel_count)
{
	struct morsedec_config config;
	morsedec_decoder_t *serial, *automatic;
	float *power;

	md_config_init(&config);
	config.sample_rate = 192000;
	config.max_frequency = 20000;
	config.max_channels = channel_count;
	serial = md_new_with_threads(&config, 1);
	automatic = md_new_with_threads(&config, 0);
	assert(serial && automatic);
	assert(md_get_thread_count(serial) == 1);
	assert(md_get_thread_count(automatic) >= 1 &&
	       md_get_thread_count(automatic) <= 8);
	power = calloc((size_t)serial->bins, sizeof(*power));
	assert(power);
	for (size_t i = 0; i < channel_count; i++) {
		int bin = 20 + (int)i * 12;
		assert(bin < serial->bins - 11);
		assert(md_channel_new(serial, bin));
		assert(md_channel_new(automatic, bin));
	}
	for (int frame = 0; frame < 240; frame++) {
		for (int i = 0; i < serial->bins; i++)
			power[i] = .01f;
		for (size_t i = 0; i < channel_count; i++) {
			int bin = 20 + (int)i * 12;
			int mark = (frame + (int)(7 * i)) % 48 < 30;
			if (mark) {
				power[bin] = 100;
				power[bin - 1] = power[bin + 1] = 8;
			}
		}
		assert(
		    md_process_spectrum(serial, power, (size_t)serial->bins));
		assert(md_process_spectrum(automatic, power,
					   (size_t)automatic->bins));
		compare(serial, automatic);
	}
	free(power);
	md_delete(serial);
	md_delete(automatic);
}
#endif

static void audio_case(size_t threads, uint32_t rate, int iq)
{
	struct morsedec_config config;
	morsedec_decoder_t *a, *b;
	float samples[2048];
	int16_t pcm[2048];
	size_t offset = 0, peak = 0;

	md_config_init(&config);
	config.sample_rate = rate;
	if (rate == 16000)
		config.hop_size = 80;
	if (rate == 32000)
		config.hop_size = 640;
	config.min_frequency = iq ? -1800 : 200;
	config.max_frequency = 2200;
	config.max_channels = 8;
	a = iq ? md_new_iq_with_threads(&config, 1)
	       : md_new_with_threads(&config, 1);
	b = iq ? md_new_iq_with_threads(&config, threads)
	       : md_new_with_threads(&config, threads);
	assert(a && b);
	for (size_t step = 0; offset < (size_t)rate * 7; step++) {
		size_t count = step % 3 == 0 ? 1 : step % 3 == 1 ? 173 : 1024;
		for (size_t i = 0; i < count; i++) {
			double re = 0, im = 0, t = (double)(offset + i) / rate;
			for (int k = 0; k < 6; k++) {
				double hz =
				    iq ? -1400 + k * 550 : 400 + k * 300;
				if (((offset + i + k * rate / 7) /
				     (rate / 12)) %
					6 <
				    3) {
					re += .08 * cos(2 * MD_PI * hz * t);
					im += .08 * sin(2 * MD_PI * hz * t);
				}
			}
			if (iq) {
				samples[2 * i] = (float)re;
				samples[2 * i + 1] = (float)im;
				pcm[2 * i] = (int16_t)(re * 32767);
				pcm[2 * i + 1] = (int16_t)(im * 32767);
			} else {
				samples[i] = (float)re;
				pcm[i] = (int16_t)(re * 32767);
			}
		}
		if (step == 64) {
			samples[0] = NAN;
			samples[1] = INFINITY;
		}
		if (iq && step % 2) {
			assert(md_process_iq_s16(a, pcm, count));
			assert(md_process_iq_s16(b, pcm, count / 2));
			assert(md_process_iq_s16(b, pcm + 2 * (count / 2),
						 count - count / 2));
		} else if (iq) {
			assert(md_process_iq(a, samples, count));
			/* Different chunks must preserve every completed hop.
			 */
			assert(md_process_iq(b, samples, count / 2));
			assert(md_process_iq(b, samples + 2 * (count / 2),
					     count - count / 2));
		} else if (step % 2) {
			assert(md_process_s16(a, pcm, count));
			assert(md_process_s16(b, pcm, count / 2));
			assert(md_process_s16(b, pcm + count / 2,
					      count - count / 2));
		} else {
			assert(md_process(a, samples, count));
			assert(md_process(b, samples, count / 2));
			assert(md_process(b, samples + count / 2,
					  count - count / 2));
		}
		offset += count;
		compare(a, b);
		if (b->count > peak)
			peak = b->count;
	}
	assert(peak >= 4);
	assert(md_flush(a) && md_flush(b));
	compare(a, b);
	assert(!md_process(b, samples, 1) && errno == EINVAL);
	md_delete(a);
	md_delete(b);
}

#ifdef MD_PARALLEL
static void *independent(void *argument)
{
	morsedec_decoder_t *d = argument;
	float power[512];
	for (int i = 0; i < 700; i++) {
		for (int j = 0; j < d->bins; j++)
			power[j] = .01f;
		for (int k = 0; k < 4; k++) {
			int bin = 20 + k * 25;
			if ((i + 3 * k) % 24 < 12) {
				power[bin] = 100;
				power[bin - 1] = power[bin + 1] = 8;
			}
		}
		assert(md_process_spectrum(d, power, (size_t)d->bins));
	}
	assert(md_flush(d));
	return NULL;
}
#endif

static void channel_admission_case(void)
{
	struct morsedec_config config;
	md_config_init(&config);
	config.max_channels = 2;
	morsedec_decoder_t *d = md_new_with_threads(&config, 1);
	assert(d && md_pin_frequency(d, 350));
	uint64_t pinned = d->current->id;
	float spectrum[128];
	assert(d->bins == sizeof(spectrum) / sizeof(*spectrum));
	for (int i = 0; i < d->bins; i++)
		spectrum[i] = .001f;
	for (int i = 0; i < 16; i++)
		assert(md_process_spectrum(d, spectrum, d->bins));

	spectrum[48] = 1;
	for (int i = 0; i < 120; i++)
		assert(md_process_spectrum(d, spectrum, d->bins));
	assert(d->count == 2 && d->order[1]->bin == 48);
	uint64_t original = d->order[1]->id;

	/* An onset takes the unconfirmed slot and leaves the pin intact. */
	spectrum[90] = 2;
	for (int i = 0; i < 8; i++)
		assert(md_process_spectrum(d, spectrum, d->bins));
	assert(d->count == 2 && d->order[0]->id == pinned);
	assert(d->order[1]->bin == 90 && d->order[1]->id != original);

	/* Persistent, unkeyed power retires and cannot claim the slot again
	 * until another onset. */
	for (int i = 0; i < 900; i++)
		assert(md_process_spectrum(d, spectrum, d->bins));
	assert(d->count == 1 && d->order[0]->id == pinned);
	md_delete(d);
}

int main(void)
{
	channel_admission_case();
	assert(!md_get_thread_count(NULL));
	band_arithmetic_case();
	idle_chunk_case(0);
	idle_chunk_case(1);
	idle_spectrum_case();
	silent_spectrum_channel_case();
#ifdef MD_PARALLEL
	const size_t budgets[] = {0, 1, 2, 4};
	for (size_t i = 0; i < sizeof(budgets) / sizeof(*budgets); i++) {
		lifecycle_case(budgets[i]);
		spectrum_case(budgets[i]);
		audio_case(budgets[i], 8000, 0);
		audio_case(budgets[i], 48000, 1);
	}
	auto_scale_case(64);
	auto_scale_case(128);
	audio_case(4, 16000, 0);
	audio_case(2, 32000, 1);
	{
		pthread_t threads[2];
		morsedec_decoder_t *a = md_new_with_threads(NULL, 4);
		morsedec_decoder_t *b = md_new_with_threads(NULL, 2);
		assert(a && b);
		for (int i = 0; i < 4; i++)
			assert(md_channel_new(a, 20 + i * 25) &&
			       md_channel_new(b, 20 + i * 25));
		assert(!pthread_create(&threads[0], NULL, independent, a));
		assert(!pthread_create(&threads[1], NULL, independent, b));
		assert(!pthread_join(threads[0], NULL));
		assert(!pthread_join(threads[1], NULL));
		md_delete(a);
		md_delete(b);
	}
#ifdef MD_WRAP_THREADS
	for (int i = 0; i < 3; i++) {
		create_fail_after = i;
		assert(!md_new_with_threads(NULL, 4) && errno == EAGAIN);
	}
	{
		morsedec_decoder_t *d = md_new(NULL);
		size_t count;
		assert(d);
		count = md_get_thread_count(d);
		md_delete(d);
		for (size_t i = 0; i + 1 < count; i++) {
			create_fail_after = (int)i;
			d = md_new(NULL);
			assert(d && md_get_thread_count(d) == 1);
			md_delete(d);
		}
	}
	for (int i = 0; i < 50; i++) {
		morsedec_decoder_t *d;
		calloc_fail_after = i;
		d = md_new_with_threads(NULL, 4);
		assert(d || errno == ENOMEM);
		calloc_fail_after = -1;
		md_delete(d);
	}
#endif
#else
	lifecycle_case(0);
	spectrum_case(0);
	audio_case(1, 8000, 0);
	audio_case(0, 48000, 1);
	audio_case(1, 16000, 0);
	audio_case(0, 32000, 1);
	assert(!md_new_with_threads(NULL, 2) && errno == ENOTSUP);
	assert(!md_new_iq_with_threads(NULL, 2) && errno == ENOTSUP);
#endif
	for (int i = 0; i < 20; i++) {
		morsedec_decoder_t *d = md_new(NULL);
		assert(d && md_reset(d));
		md_delete(d);
	}
	puts("Parallel decoder checks passed");
	return 0;
}
