/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * libmorsedec - streaming multichannel Morse code decoding library.
 * Copyright (C) 2026 Gong BI1XJT
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */
#include "internal.h"
#include <simde/x86/sse.h>

void md_config_init(struct morsedec_config *config)
{
	if (config)
		*config =
		    (struct morsedec_config){48000, 0, 0, 200, 1200, 32, 0};
}

static int configure(struct morsedec_decoder *d,
		     const struct morsedec_config *c)
{
	double n, hop, first, limit, dt;
	if (!c->sample_rate || !md_finite(c->min_frequency) ||
	    !md_finite(c->max_frequency) ||
	    c->min_frequency < (d->iq ? -(double)c->sample_rate / 2 : 0) ||
	    c->max_frequency <= c->min_frequency ||
	    c->max_frequency > c->sample_rate / 2.0 || !c->max_channels ||
	    c->max_channels > SIZE_MAX / sizeof(struct md_channel) ||
	    !md_finite(c->initial_wpm) || c->initial_wpm < 0 ||
	    (c->initial_wpm > 0 && (c->initial_wpm < 5 || c->initial_wpm > 80)))
		return md_fail(EINVAL);
	n = c->fft_size ? (double)c->fft_size
			: 2 * floor(c->sample_rate * .064 + .5);
	hop = c->hop_size ? (double)c->hop_size
			  : floor(c->sample_rate * MD_TICK + .5);
	if (n < 64 || n > INT_MAX || fmod(n, 2) != 0 || hop < 1 || hop > n)
		return md_fail(EINVAL);
	dt = hop / c->sample_rate;
	if (dt < .005 || dt > .020)
		return md_fail(EINVAL);
	first = floor(c->min_frequency * n / c->sample_rate + .5);
	limit = floor(c->max_frequency * n / c->sample_rate + .5);
	/* Include Nyquist when the requested exclusive bound rounds above it.
	 */
	limit = fmin(limit, d->iq ? n / 2 : n / 2 + 1);
	if (limit - first < 32 || first < (d->iq ? -n / 2 : 0) ||
	    limit > (d->iq ? n / 2 : n / 2 + 1))
		return md_fail(EINVAL);
	d->config = *c;
	d->geometry = (struct morsedec_geometry){c->sample_rate,
						 (size_t)n,
						 (size_t)hop,
						 (size_t)(limit - first),
						 first * c->sample_rate / n,
						 c->sample_rate / n,
						 dt};
	d->first_bin = (int)first;
	d->bins = (int)(limit - first);
	d->tick_scale = dt / MD_TICK;
	d->band_decay = powf(0.97f, d->tick_scale);
	d->peak_decay = powf(0.8f, d->tick_scale);
	d->floor_decay = powf(0.99f, d->tick_scale);
	d->history_size = md_frames(d, 200);
	d->warmup = md_frames(d, 8);
	d->merge_period = md_frames(d, 32);
	d->silent_channel_limit = 2 * md_frames(d, 141);
	if ((size_t)d->bins >
	    SIZE_MAX / (size_t)d->history_size / sizeof(float))
		return md_fail(EINVAL);
	return MORSEDEC_SUCCESS;
}

static void md_free_band(struct morsedec_decoder *d)
{
	free(d->power);
	free(d->smooth);
	free(d->ratio);
	free(d->peaks);
	free(d->zero_spectrum);
	free(d->history);
}

static int md_alloc_band(struct morsedec_decoder *d)
{
	size_t bins = (size_t)d->bins;
	d->power = calloc(bins, sizeof(float));
	d->smooth = calloc(bins, sizeof(float));
	d->ratio = calloc(bins, sizeof(float));
	d->peaks = calloc(bins, 1);
	d->zero_spectrum = calloc(bins, sizeof(float));
	d->history = calloc(bins * (size_t)d->history_size, sizeof(float));
	return d->power && d->smooth && d->ratio && d->peaks &&
	       d->zero_spectrum && d->history;
}

static morsedec_decoder_t *new_decoder(const struct morsedec_config *config,
				       int iq, size_t threads)
{
	struct morsedec_config defaults;
	struct morsedec_decoder *d = calloc(1, sizeof(*d));
	if (!d) {
		errno = ENOMEM;
		return NULL;
	}
	md_config_init(&defaults);
	if (iq)
		defaults.min_frequency = -1200;
	d->iq = iq;
	if (!configure(d, config ? config : &defaults))
		goto fail;
	d->model = calloc(1, sizeof(*d->model));
	if (!d->model || !md_model_init(d->model)) {
		errno = ENOMEM;
		goto fail;
	}
	/* Count all per-channel payload, including the two handle-owned index
	 * slots. Scratch storage is embedded in the channel, never on demand.
	 */
	size_t channel_bytes =
	    sizeof(struct md_channel) + 2 * sizeof(struct md_channel *);
	if (channel_bytes > MD_CHANNEL_MEMORY_LIMIT ||
	    (size_t)d->model->count >
		(MD_CHANNEL_MEMORY_LIMIT - channel_bytes) /
		    sizeof(struct md_word_state)) {
		errno = EOVERFLOW;
		goto fail;
	}
	if (!md_alloc_band(d)) {
		errno = ENOMEM;
		goto fail;
	}
	d->history_silent = calloc((size_t)d->history_size, 1);
	d->channels = calloc(d->config.max_channels, sizeof(*d->channels));
	d->order = calloc(d->config.max_channels, sizeof(*d->order));
	d->jobs = calloc(d->config.max_channels, sizeof(*d->jobs));
	if (!d->history_silent || !d->channels || !d->order || !d->jobs) {
		errno = ENOMEM;
		goto fail;
	}
	memset(d->history_silent, 1, (size_t)d->history_size);
	d->band_silent = 1;
	for (size_t i = 0; i < d->config.max_channels; i++) {
		d->channels[i].word.states = calloc(
		    (size_t)d->model->count, sizeof(struct md_word_state));
		if (!d->channels[i].word.states) {
			errno = ENOMEM;
			goto fail;
		}
	}
	if (!md_frontend_init(d) || !md_parallel_init(d, threads))
		goto fail;
	return d;
fail: {
	int error = errno;
	md_delete(d);
	errno = error;
	return NULL;
}
}

morsedec_decoder_t *md_new(const struct morsedec_config *config)
{
	return md_new_with_threads(config, 0);
}

morsedec_decoder_t *md_new_iq(const struct morsedec_config *config)
{
	return md_new_iq_with_threads(config, 0);
}

morsedec_decoder_t *md_new_with_threads(const struct morsedec_config *config,
					size_t threads)
{
	return new_decoder(config, 0, threads);
}

morsedec_decoder_t *md_new_iq_with_threads(const struct morsedec_config *config,
					   size_t threads)
{
	return new_decoder(config, 1, threads);
}

size_t md_get_thread_count(const morsedec_decoder_t *d)
{
	return d ? d->thread_count : 0;
}

void md_delete(morsedec_decoder_t *d)
{
	if (!d)
		return;
	md_parallel_delete(d);
	if (d->plan)
		fftwf_destroy_plan(d->plan);
	fftwf_free(d->fft_input);
	fftwf_free(d->fft_iq);
	fftwf_free(d->fft_output);
	free(d->audio);
	free(d->quadrature);
	free(d->window);
	md_free_band(d);
	free(d->history_silent);
	if (d->channels)
		for (size_t i = 0; i < d->config.max_channels; i++)
			free(d->channels[i].word.states);
	free(d->channels);
	free(d->order);
	free(d->jobs);
	free(d->model);
	free(d);
}

int md_reset(morsedec_decoder_t *d)
{
	if (!d)
		return md_fail(EINVAL);
	memset(d->audio, 0, d->geometry.fft_size * sizeof(*d->audio));
	if (d->iq)
		memset(d->quadrature, 0,
		       d->geometry.fft_size * sizeof(*d->quadrature));
	memset(d->power, 0, (size_t)d->bins * sizeof(float));
	memset(d->smooth, 0, (size_t)d->bins * sizeof(float));
	memset(d->ratio, 0, (size_t)d->bins * sizeof(float));
	memset(d->peaks, 0, (size_t)d->bins);
	memset(d->history, 0,
	       (size_t)d->history_size * (size_t)d->bins * sizeof(float));
	memset(d->history_silent, 1, (size_t)d->history_size);
	for (size_t i = 0; i < d->config.max_channels; i++)
		d->channels[i].used = 0;
	d->frames = 0;
	d->retune_remainder = 0;
	d->count = 0;
	d->current = NULL;
	d->sample_pos = d->hop_fill = 0;
	d->silent_samples = d->geometry.fft_size;
	d->band_silent = 1;
	d->mode = d->flushed = 0;
	d->noise = 0;
	return MORSEDEC_SUCCESS;
}

static void md_shift_row(float *dst, int dst_bins, const float *src,
			 int src_bins, int64_t delta)
{
	int64_t start = delta > 0 ? delta : 0;
	int64_t end = delta + src_bins;
	if (end > dst_bins)
		end = dst_bins;
	if (start >= end) {
		memset(dst, 0, (size_t)dst_bins * sizeof(*dst));
		return;
	}
	memmove(dst + start, src + (start - delta),
		(size_t)(end - start) * sizeof(*dst));
	memset(dst, 0, (size_t)start * sizeof(*dst));
	memset(dst + end, 0, (size_t)(dst_bins - end) * sizeof(*dst));
}

static void md_shift_input(struct morsedec_decoder *d, double shift_hz)
{
	if (!shift_hz || d->silent_samples == d->geometry.fft_size)
		return;
	/* Rotate buffered I/Q into the new frame of reference. Use unit
	 * phase at the next sample so phase-continuous retunes can straddle
	 * an FFT window without a synthetic frequency step. */
	double angle = 6.283185307179586 * shift_hz / d->geometry.sample_rate;
	double step_re = cos(angle), step_im = sin(angle);
	size_t n = d->geometry.fft_size;
	double re = cos(-angle * n), im = sin(-angle * n);
	for (size_t i = 0, pos = d->sample_pos; i < n; i++) {
		float x = d->audio[pos], y = d->quadrature[pos];
		d->audio[pos] = (float)(x * re - y * im);
		d->quadrature[pos] = (float)(x * im + y * re);
		double next_re = re * step_re - im * step_im;
		im = re * step_im + im * step_re;
		re = next_re;
		if (++pos == n)
			pos = 0;
	}
}

int md_retune_iq(morsedec_decoder_t *d, double shift_hz, float min_frequency,
		 float max_frequency)
{
	if (!d || !d->iq || d->flushed ||
	    !(fabs(shift_hz) <= d->geometry.sample_rate))
		return md_fail(EINVAL);
	struct morsedec_decoder layout = {.iq = 1};
	struct morsedec_config config = d->config;
	config.min_frequency = min_frequency;
	config.max_frequency = max_frequency;
	if (!configure(&layout, &config))
		return MORSEDEC_FAILURE;

	double shift = shift_hz / d->geometry.bin_spacing + d->retune_remainder;
	int64_t rounded = (int64_t)floor(shift + .5);
	int64_t delta = (int64_t)d->first_bin - layout.first_bin + rounded;
	int resize = layout.bins != d->bins;
	struct morsedec_decoder *target = resize ? &layout : d;
	if (resize && !md_alloc_band(target)) {
		md_free_band(target);
		return md_fail(ENOMEM);
	}
	if (resize || delta) {
		md_shift_row(target->smooth, layout.bins, d->smooth, d->bins,
			     delta);
		md_shift_row(target->ratio, layout.bins, d->ratio, d->bins,
			     delta);
		for (int row = 0; row < d->history_size; row++) {
			if (d->history_silent[row])
				continue;
			md_shift_row(
			    target->history + (size_t)row * layout.bins,
			    layout.bins, d->history + (size_t)row * d->bins,
			    d->bins, delta);
		}
	}
	if (resize) {
		md_free_band(d);
		d->power = layout.power;
		d->smooth = layout.smooth;
		d->ratio = layout.ratio;
		d->peaks = layout.peaks;
		d->zero_spectrum = layout.zero_spectrum;
		d->history = layout.history;
	}
	if (delta <= -(int64_t)d->bins || delta >= layout.bins) {
		memset(d->audio, 0, d->geometry.fft_size * sizeof(*d->audio));
		memset(d->quadrature, 0,
		       d->geometry.fft_size * sizeof(*d->quadrature));
		memset(d->history_silent, 1, (size_t)d->history_size);
		d->silent_samples = d->geometry.fft_size;
		d->noise = 0;
	} else {
		md_shift_input(d, shift_hz);
	}
	d->config = config;
	d->geometry = layout.geometry;
	d->first_bin = layout.first_bin;
	d->bins = layout.bins;
	d->retune_remainder = shift - rounded;
	memset(d->power, 0, (size_t)d->bins * sizeof(*d->power));
	memset(d->peaks, 0, (size_t)d->bins * sizeof(*d->peaks));

	size_t survivors = 0;
	for (size_t i = 0; i < d->count; i++) {
		struct md_channel *c = d->order[i];
		int64_t bin = c->bin + delta;
		if (bin < 10 || bin >= d->bins - 10) {
			if (d->current == c)
				d->current = NULL;
			c->used = 0;
		} else {
			c->bin = (int)bin;
			d->order[survivors++] = c;
		}
	}
	d->count = survivors;
	md_band_select(d);
	return MORSEDEC_SUCCESS;
}

int md_get_geometry(const morsedec_decoder_t *d, struct morsedec_geometry *g)
{
	if (!d || !g)
		return md_fail(EINVAL);
	*g = d->geometry;
	return MORSEDEC_SUCCESS;
}

static size_t md_input_span(const struct morsedec_decoder *d, size_t count)
{
	size_t ring = d->geometry.fft_size - d->sample_pos;
	size_t hop = d->geometry.hop_size - d->hop_fill;
	size_t span = ring < hop ? ring : hop;

	return count < span ? count : span;
}

static void md_input_advance(struct morsedec_decoder *d, size_t span,
			     int nonzero)
{
	size_t n = d->geometry.fft_size;

	/* Count only contiguous spans known to be zero. The FFT may be
	 * skipped after they cover the entire aperture. */
	d->silent_samples = nonzero ? 0 : d->silent_samples + span;
	if (d->silent_samples > n)
		d->silent_samples = n;
	d->sample_pos += span;
	if (d->sample_pos == n)
		d->sample_pos = 0;
	d->hop_fill += span;
	if (d->hop_fill == d->geometry.hop_size) {
		d->hop_fill = 0;
		md_frontend_frame(d);
	}
}

static float md_pcm_float(float x)
{
	return md_finite(x) ? md_clamp(x, -1, 1) : 0;
}

#if defined(SIMDE_X86_SSE_NATIVE) && FLT_EVAL_METHOD == 0
static inline simde__m128 md_pcm_float4(simde__m128 x)
{
	simde__m128 inf = simde_mm_set1_ps(INFINITY);
	/* Inspect only the exponent, so signaling NaNs are never compared. */
	simde__m128 valid = simde_mm_cmplt_ps(simde_mm_and_ps(x, inf), inf);
	x = simde_mm_and_ps(x, valid);
	return simde_mm_max_ps(simde_mm_set1_ps(-1),
			       simde_mm_min_ps(simde_mm_set1_ps(1), x));
}
#endif

static int md_input_idle(const struct morsedec_decoder *d)
{
	return !d->count && d->silent_samples == d->geometry.fft_size;
}

static int md_input_skip_idle(struct morsedec_decoder *d, size_t count)
{
	size_t n = d->geometry.fft_size, hop = d->geometry.hop_size;
	size_t tail = d->hop_fill + count % hop;
	size_t frames = count / hop + tail / hop;
	if (frames > UINT64_MAX - d->frames)
		return 0;
	size_t length = count < n ? count : n;
	size_t first = n - d->sample_pos;
	if (first > length)
		first = length;
	/* Preserve the sample ring exactly, including replacement of -0. */
	memset(d->audio + d->sample_pos, 0, first * sizeof(*d->audio));
	memset(d->audio, 0, (length - first) * sizeof(*d->audio));
	if (d->iq) {
		memset(d->quadrature + d->sample_pos, 0,
		       first * sizeof(*d->quadrature));
		memset(d->quadrature, 0,
		       (length - first) * sizeof(*d->quadrature));
	}
	d->hop_fill = tail % hop;
	d->sample_pos = (d->sample_pos + count % n) % n;
	md_band_idle(d, frames);
	return 1;
}

static size_t md_input_zero_prefix(const void *samples, size_t count,
				   size_t sample_bytes)
{
	static const unsigned char zeros[4096];
	const unsigned char *input = samples;
	size_t block = sizeof(zeros) / sample_bytes, prefix = 0;

	while (count) {
		size_t span = count < block ? count : block;
		size_t bytes = span * sample_bytes;
		if (memcmp(input, zeros, bytes))
			break;
		input += bytes;
		prefix += span;
		count -= span;
	}
	return prefix;
}

static inline size_t md_input_skip_zeros(struct morsedec_decoder *d,
					 const void *samples, size_t count,
					 size_t sample_bytes)
{
	if (count < d->geometry.hop_size || !md_input_idle(d))
		return 0;
	size_t zeros = md_input_zero_prefix(samples, count, sample_bytes);
	return zeros && md_input_skip_idle(d, zeros) ? zeros : 0;
}

static void md_input_float(struct morsedec_decoder *d, const float *samples,
			   size_t count, size_t components)
{
	while (count) {
		size_t zeros = md_input_skip_zeros(
		    d, samples, count, components * sizeof(*samples));
		if (zeros) {
			samples += components * zeros;
			count -= zeros;
			continue;
		}
		size_t span = md_input_span(d, count);
		float *audio = d->audio + d->sample_pos;
		size_t i = 0;
		int nonzero = 0;
#if defined(SIMDE_X86_SSE_NATIVE) && FLT_EVAL_METHOD == 0
		simde__m128 zero = simde_mm_setzero_ps(), seen = zero;
		if (components == 2) {
			float *q = d->quadrature + d->sample_pos;
			for (; i + 4 <= span; i += 4) {
				simde__m128 ab =
				    simde_mm_loadu_ps(samples + 2 * i);
				simde__m128 cd =
				    simde_mm_loadu_ps(samples + 2 * i + 4);
				simde__m128 re =
				    md_pcm_float4(simde_mm_shuffle_ps(
					ab, cd, SIMDE_MM_SHUFFLE(2, 0, 2, 0)));
				simde__m128 im =
				    md_pcm_float4(simde_mm_shuffle_ps(
					ab, cd, SIMDE_MM_SHUFFLE(3, 1, 3, 1)));
				simde_mm_storeu_ps(audio + i, re);
				simde_mm_storeu_ps(q + i, im);
				seen = simde_mm_or_ps(
				    seen, simde_mm_or_ps(
					      simde_mm_cmpneq_ps(re, zero),
					      simde_mm_cmpneq_ps(im, zero)));
			}
		} else {
			for (; i + 4 <= span; i += 4) {
				simde__m128 x = md_pcm_float4(
				    simde_mm_loadu_ps(samples + i));
				simde_mm_storeu_ps(audio + i, x);
				seen = simde_mm_or_ps(
				    seen, simde_mm_cmpneq_ps(x, zero));
			}
		}
		nonzero = simde_mm_movemask_ps(seen);
#endif
		for (size_t j = i; j < span; j++) {
			float x = md_pcm_float(samples[components * j]);
			audio[j] = x;
			nonzero |= x != 0;
		}
		if (components == 2) {
			float *q = d->quadrature + d->sample_pos;
			for (; i < span; i++) {
				float x = md_pcm_float(samples[2 * i + 1]);
				q[i] = x;
				nonzero |= x != 0;
			}
		}
		md_input_advance(d, span, nonzero);
		samples += components * span;
		count -= span;
	}
}

static void md_input_s16(struct morsedec_decoder *d, const int16_t *samples,
			 size_t count, size_t components)
{
	while (count) {
		size_t zeros = md_input_skip_zeros(
		    d, samples, count, components * sizeof(*samples));
		if (zeros) {
			samples += components * zeros;
			count -= zeros;
			continue;
		}
		size_t span = md_input_span(d, count);
		float *audio = d->audio + d->sample_pos;
		int nonzero = 0;
		for (size_t i = 0; i < span; i++) {
			int x = samples[components * i];
			audio[i] = x / 32768.0f;
			nonzero |= x;
		}
		if (components == 2) {
			float *q = d->quadrature + d->sample_pos;
			for (size_t i = 0; i < span; i++) {
				int x = samples[2 * i + 1];
				q[i] = x / 32768.0f;
				nonzero |= x;
			}
		}
		md_input_advance(d, span, nonzero);
		samples += components * span;
		count -= span;
	}
}

static void md_input_silence(struct morsedec_decoder *d, size_t count)
{
	while (count) {
		if (md_input_idle(d) && md_input_skip_idle(d, count))
			return;
		size_t span = md_input_span(d, count);
		memset(d->audio + d->sample_pos, 0, span * sizeof(*d->audio));
		if (d->iq)
			memset(d->quadrature + d->sample_pos, 0,
			       span * sizeof(*d->quadrature));
		md_input_advance(d, span, 0);
		count -= span;
	}
}

int md_process(morsedec_decoder_t *d, const float *samples, size_t count)
{
	if (!d || d->iq || (!samples && count) || d->mode == 2 || d->flushed)
		return md_fail(EINVAL);
	d->mode = 1;
	md_input_float(d, samples, count, 1);
	return MORSEDEC_SUCCESS;
}

int md_process_s16(morsedec_decoder_t *d, const int16_t *samples, size_t count)
{
	if (!d || d->iq || (!samples && count) || d->mode == 2 || d->flushed)
		return md_fail(EINVAL);
	d->mode = 1;
	md_input_s16(d, samples, count, 1);
	return MORSEDEC_SUCCESS;
}

int md_process_iq(morsedec_decoder_t *d, const float *interleaved, size_t count)
{
	if (!d || !d->iq || (!interleaved && count) || count > SIZE_MAX / 2 ||
	    d->mode == 2 || d->flushed)
		return md_fail(EINVAL);
	d->mode = 1;
	md_input_float(d, interleaved, count, 2);
	return MORSEDEC_SUCCESS;
}

int md_process_iq_s16(morsedec_decoder_t *d, const int16_t *interleaved,
		      size_t count)
{
	if (!d || !d->iq || (!interleaved && count) || count > SIZE_MAX / 2 ||
	    d->mode == 2 || d->flushed)
		return md_fail(EINVAL);
	d->mode = 1;
	md_input_s16(d, interleaved, count, 2);
	return MORSEDEC_SUCCESS;
}

int md_process_spectrum(morsedec_decoder_t *d, const float *power, size_t count)
{
	if (!d || !power || count != (size_t)d->bins || d->mode == 1 ||
	    d->flushed)
		return md_fail(EINVAL);
	d->mode = 2;
	int nonzero = 0;
	for (int i = 0; i < d->bins; i++) {
		d->power[i] =
		    md_finite(power[i]) && power[i] > 0 ? power[i] : 0;
		nonzero |= d->power[i] > 0;
	}
	if (nonzero)
		md_band_frame(d, d->power);
	else if (d->count)
		md_band_silence(d);
	else
		md_band_idle(d, 1);
	return MORSEDEC_SUCCESS;
}

int md_flush(morsedec_decoder_t *d)
{
	if (!d)
		return md_fail(EINVAL);
	if (d->flushed)
		return MORSEDEC_SUCCESS;
	/* Drain FFT and delayed keying observations before WFST finalization.
	 */
	if (d->mode != 2) {
		if (d->hop_fill)
			md_input_silence(d, d->geometry.hop_size - d->hop_fill);
		md_input_silence(d, d->geometry.sample_rate);
	} else {
		for (int i = 0; i < md_frames(d, 100); i++)
			md_band_silence(d);
	}
	for (size_t i = 0; i < d->count; i++) {
		struct md_channel *c = d->order[i];
		c->quiet = md_frames(d, 100);
		md_wfst_flush(d, c);
		if (c->state == 0 && c->stats.trained) {
			c->state = 1;
			c->age = 0;
		}
	}
	/* A short transmission may first become eligible during the explicit
	 * flush, after the last band frame has already selected its channel. */
	md_band_select(d);
	d->flushed = 1;
	return MORSEDEC_SUCCESS;
}

static enum morsedec_state state(const struct morsedec_decoder *d,
				 const struct md_channel *c)
{
	int decoding = c->state == 1 && c->age < md_frames(d, 140);
	return (enum morsedec_state)((c->pinned ? 3 : 1) + decoding);
}

enum morsedec_state md_get_state(const morsedec_decoder_t *d)
{
	return d && d->current ? state(d, d->current) : MORSEDEC_STATE_NONE;
}

size_t md_get_channel_count(const morsedec_decoder_t *d)
{
	return d ? d->count : 0;
}

static const struct md_message *md_channel_snapshot(const struct md_channel *c)
{
	return c->preview.count ? &c->preview : &c->message;
}

int md_get_channel(const morsedec_decoder_t *d, size_t index,
		   struct morsedec_channel *channel)
{
	const struct md_channel *c;
	if (!d || !channel || index >= d->count)
		return md_fail(EINVAL);
	c = d->order[index];
	*channel = (struct morsedec_channel){
	    c->id,
	    state(d, c),
	    d->geometry.first_frequency + c->bin * d->geometry.bin_spacing,
	    10 * log10f(md_max(1, c->square)) - 10,
	    md_speed(&c->stats),
	    c->probability,
	    c->strength,
	    md_channel_snapshot(c)->count};
	return MORSEDEC_SUCCESS;
}

int md_set_frequency(morsedec_decoder_t *d, float hz)
{
	return hz == 0 ? md_unpin_frequency(d) : md_pin_frequency(d, hz);
}

int md_unpin_frequency(morsedec_decoder_t *d)
{
	if (!d || d->flushed)
		return md_fail(EINVAL);
	if (d->current)
		d->current->pinned = 0;
	return MORSEDEC_SUCCESS;
}

int md_pin_frequency(morsedec_decoder_t *d, float hz)
{
	int bin;
	struct md_channel *selected = NULL;
	if (!d || !md_finite(hz) || (!d->iq && hz < 0) || d->flushed)
		return md_fail(EINVAL);
	bin = (int)md_clamp64(nearbyint((hz - d->geometry.first_frequency) /
					d->geometry.bin_spacing),
			      10, d->bins - 11);
	for (size_t i = 0; i < d->count; i++) {
		struct md_channel *c = d->order[i];
		if (abs(c->bin - bin) <= 2 &&
		    (!selected || abs(c->bin - bin) < abs(selected->bin - bin)))
			selected = c;
	}
	if (!selected)
		selected = md_channel_new(d, bin);
	if (!selected)
		return md_fail(ENOSPC);
	if (d->current)
		d->current->pinned = 0;
	selected->pinned = 1;
	d->current = selected;
	return MORSEDEC_SUCCESS;
}

float md_get_frequency(const morsedec_decoder_t *d)
{
	return d && d->current ? d->geometry.first_frequency +
				     d->current->bin * d->geometry.bin_spacing
			       : -1;
}

float md_get_snr(const morsedec_decoder_t *d)
{
	return d && d->current ? 10 * log10f(md_max(1, d->current->square)) - 10
			       : -1;
}

float md_get_wpm(const morsedec_decoder_t *d)
{
	return d && d->current ? md_speed(&d->current->stats) : -1;
}

static const struct md_channel *find_channel(const morsedec_decoder_t *d,
					     uint64_t id)
{
	if (!id)
		return d->current;
	for (size_t i = 0; i < d->count; i++)
		if (d->order[i]->id == id)
			return d->order[i];
	return NULL;
}

int md_get_characters(const morsedec_decoder_t *d, uint64_t id,
		      const struct morsedec_character **characters,
		      size_t *count)
{
	const struct md_channel *c;
	if (!d || !characters || !count)
		return md_fail(EINVAL);
	c = find_channel(d, id);
	if (!c && id)
		return md_fail(ENOENT);
	const struct md_message *message = c ? md_channel_snapshot(c) : NULL;
	*characters = message ? message->chars : NULL;
	*count = message ? message->count : 0;
	return MORSEDEC_SUCCESS;
}

int md_get_text(const morsedec_decoder_t *d, uint64_t id, char *buffer,
		size_t capacity, size_t *required)
{
	const struct morsedec_character *chars;
	size_t count, need = 1, pos = 0;
	if (!required || (!buffer && capacity))
		return md_fail(EINVAL);
	if (!md_get_characters(d, id, &chars, &count))
		return MORSEDEC_FAILURE;
	for (size_t i = 0; i < count; i++)
		need += 1 + (size_t)chars[i].word_end;
	*required = need;
	if (!buffer && !capacity)
		return MORSEDEC_SUCCESS;
	if (capacity < need)
		return md_fail(ENOSPC);
	for (size_t i = 0; i < count; i++) {
		buffer[pos++] = (char)chars[i].character;
		for (int j = 0; j < chars[i].word_end; j++)
			buffer[pos++] = ' ';
	}
	buffer[pos] = 0;
	return MORSEDEC_SUCCESS;
}

uint64_t md_get_frame_count(const morsedec_decoder_t *d)
{
	return d ? d->frames : 0;
}
