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

/* Use packed binary32 only when division is exact and the compiler
 * cannot contract a different multiply-add than the scalar expression. */
#if defined(SIMDE_X86_SSE_NATIVE) && !defined(__FMA__) && FLT_EVAL_METHOD == 0
#define MD_BAND_SIMD 1
#endif

struct md_channel *md_channel_new(struct morsedec_decoder *d, int bin)
{
	for (size_t i = 0; i < d->config.max_channels; i++) {
		struct md_channel *c = &d->channels[i];
		if (!c->used) {
			md_channel_init(d, c, bin);
			d->order[d->count++] = c;
			return c;
		}
	}
	return NULL;
}

static void sort_channels(struct morsedec_decoder *d)
{
	for (size_t i = 1; i < d->count; i++) {
		struct md_channel *value = d->order[i];
		size_t j = i;
		while (j && d->order[j - 1]->bin > value->bin) {
			d->order[j] = d->order[j - 1];
			j--;
		}
		d->order[j] = value;
	}
}

static void merge_channels(struct morsedec_decoder *d)
{
	if (d->count < 2)
		return;
	sort_channels(d);
	for (size_t i = d->count - 1; i > 0; i--) {
		struct md_channel *a = d->order[i - 1], *b = d->order[i];
		struct md_channel *kill;
		if (a->state >= 2 || b->state >= 2 || b->bin - a->bin > 3)
			continue;
		if (a->pinned || (a == d->current && a->state == 1))
			kill = b;
		else if (b->pinned || (b == d->current && b->state == 1))
			kill = a;
		else if (a->carrier != b->carrier)
			kill = a->carrier ? b : a;
		else
			kill = a->message.count > b->message.count ? b : a;
		kill->state = 3;
	}
}

static void md_band_smooth(struct morsedec_decoder *d, const float *s)
{
	int n = d->bins;
	float decay = d->band_decay, peak_decay = d->peak_decay;
	int i = 0;

#ifdef MD_BAND_SIMD
	simde__m128 decay4 = simde_mm_set1_ps(decay);
	simde__m128 gain4 = simde_mm_set1_ps(1 - decay);
	simde__m128 threshold = simde_mm_set1_ps(1e-12f);
	for (; i <= n - 4; i += 4) {
		simde__m128 power = simde_mm_loadu_ps(s + i);
		simde__m128 old = simde_mm_loadu_ps(d->smooth + i);
		simde__m128 value =
		    simde_mm_add_ps(simde_mm_mul_ps(decay4, old),
				    simde_mm_mul_ps(gain4, power));
		simde_mm_storeu_ps(
		    d->smooth + i,
		    simde_mm_and_ps(simde_mm_cmpge_ps(power, threshold),
				    value));
	}
#endif
	for (; i < n; i++)
		d->smooth[i] =
		    s[i] >= 1e-12f
			? (float)(decay * d->smooth[i] + (1 - decay) * s[i])
			: 0;
	i = 10;
#ifdef MD_BAND_SIMD
	simde__m128 peak_decay4 = simde_mm_set1_ps(peak_decay);
	simde__m128 peak_gain4 = simde_mm_set1_ps((1 - peak_decay) * 2);
	simde__m128 zero = simde_mm_setzero_ps(), one = simde_mm_set1_ps(1);
	simde__m128 cap = simde_mm_set1_ps(1e20f);
	for (; i <= n - 14; i += 4) {
		simde__m128 den =
		    simde_mm_max_ps(simde_mm_loadu_ps(d->smooth + i - 5),
				    simde_mm_loadu_ps(d->smooth + i + 5));
		simde__m128 valid = simde_mm_cmpgt_ps(den, zero);
		den = simde_mm_or_ps(simde_mm_and_ps(valid, den),
				     simde_mm_andnot_ps(valid, one));
		simde__m128 power = simde_mm_loadu_ps(d->smooth + i);
		simde__m128 old = simde_mm_loadu_ps(d->ratio + i);
		simde__m128 value = simde_mm_add_ps(
		    simde_mm_mul_ps(peak_decay4, old),
		    simde_mm_div_ps(simde_mm_mul_ps(peak_gain4, power), den));
		/* Keep the cap as the second operand for indeterminate inf/inf.
		 */
		simde_mm_storeu_ps(
		    d->ratio + i,
		    simde_mm_and_ps(valid, simde_mm_min_ps(value, cap)));
	}
#endif
	for (; i < n - 10; i++) {
		float den = md_max(d->smooth[i - 5], d->smooth[i + 5]);
		d->ratio[i] =
		    den > 0 ? (float)md_min(1e20f, peak_decay * d->ratio[i] +
						       (1 - peak_decay) * 2 *
							   d->smooth[i] / den)
			    : 0;
	}
}

static void md_band_find_peaks(unsigned char *peaks, const float *ratio, int n,
			       float minimum)
{
	int i = 10, next_lane = 0, end = n - 10;

#ifdef MD_BAND_SIMD
	simde__m128 threshold = simde_mm_set1_ps(minimum);
	for (; i + 4 <= end; i += 4) {
		simde__m128 value = simde_mm_loadu_ps(ratio + i);
		simde__m128 left = simde_mm_loadu_ps(ratio + i - 1);
		simde__m128 right = simde_mm_loadu_ps(ratio + i + 1);
		simde__m128 valid = simde_mm_and_ps(
		    simde_mm_cmpgt_ps(value, threshold),
		    simde_mm_and_ps(simde_mm_cmpge_ps(value, left),
				    simde_mm_cmpge_ps(value, right)));
		unsigned int mask = (unsigned int)simde_mm_movemask_ps(valid);
		int lane = next_lane;
		next_lane = 0;
		while (lane < 4) {
			unsigned int remaining = mask & (UINT32_C(15) << lane);
			if (!remaining)
				break;
			int found = remaining & 1   ? 0
				    : remaining & 2 ? 1
				    : remaining & 4 ? 2
						    : 3;
			peaks[i + found - 1] = 0;
			peaks[i + found] = 1;
			lane = found + 2;
		}
		if (lane >= 4)
			next_lane = lane - 4;
	}
#endif
	for (; i < end; i++) {
		if (next_lane) {
			next_lane = 0;
			continue;
		}
		if (ratio[i] > minimum && ratio[i] >= ratio[i - 1] &&
		    ratio[i] >= ratio[i + 1]) {
			peaks[i - 1] = 0;
			peaks[i] = 1;
			i++;
		}
	}
}

static const float *md_band_history(const struct morsedec_decoder *d, int ago)
{
	size_t row = (d->frames - (uint64_t)ago) % (uint64_t)d->history_size;
	return d->history_silent[row] ? d->zero_spectrum
				      : d->history + row * (size_t)d->bins;
}

static void md_band_remove(struct morsedec_decoder *d, size_t index)
{
	struct md_channel *c = d->order[index];
	if (d->current == c)
		d->current = NULL;
	c->used = 0;
	d->count--;
	memmove(d->order + index, d->order + index + 1,
		(d->count - index) * sizeof(*d->order));
}

static void md_band_admit(struct morsedec_decoder *d, const float *s)
{
	const float *recent = md_band_history(d, 1);
	const float *earlier = md_band_history(d, md_frames(d, 5));
	int best = -1;
	for (int i = 10; i < d->bins - 10; i++) {
		if (!d->peaks[i])
			continue;
		/* Look for an onset across two observations. Peakiness alone
		 * also fires on steady carriers and random noise maxima. */
		float baseline = md_max(earlier[i - 1], earlier[i]);
		baseline = md_max(baseline, earlier[i + 1]);
		float mark = md_min(s[i], recent[i]);
		float shoulder = md_max(s[i - 5], s[i + 5]);
		if (mark <= 2.5 * baseline || mark <= 2 * (double)shoulder)
			continue;
		if (d->count < d->config.max_channels) {
			md_channel_new(d, i);
			for (int j = -2; j <= 2; j++)
				d->peaks[i + j] = 0;
		} else if (best < 0 || s[i] > s[best]) {
			best = i;
		}
	}
	if (best < 0)
		return;

	size_t victim = d->count;
	uint64_t grace = (uint64_t)md_frames(d, 100);
	for (size_t i = 0; i < d->count; i++) {
		const struct md_channel *c = d->order[i];
		if (c->pinned || c->state == 1 || c->message.count ||
		    c->preview.count || c->decode_frame ||
		    d->frames - c->admitted_frame < grace)
			continue;
		if (victim == d->count || c->state > d->order[victim]->state ||
		    (c->state == d->order[victim]->state &&
		     c->power < d->order[victim]->power))
			victim = i;
	}
	if (victim != d->count) {
		md_band_remove(d, victim);
		md_channel_new(d, best);
	}
}

static void md_band_process(struct morsedec_decoder *d, const float *s,
			    int silent)
{
	int n = d->bins;
	size_t jobs = 0;

	d->frames++;
	int merge = d->frames % (uint64_t)d->merge_period == 0;
	if (merge)
		merge_channels(d);
	size_t history_row = d->frames % (uint64_t)d->history_size;
	d->history_silent[history_row] = (unsigned char)silent;
	if (!silent)
		memcpy(d->history + history_row * (size_t)n, s,
		       (size_t)n * sizeof(float));
	if (silent) {
		if (!d->band_silent) {
			memset(d->power, 0, (size_t)n * sizeof(*d->power));
			memset(d->smooth, 0, (size_t)n * sizeof(*d->smooth));
			memset(d->ratio, 0, (size_t)n * sizeof(*d->ratio));
			memset(d->peaks, 0, (size_t)n * sizeof(*d->peaks));
		}
		d->band_silent = 1;
	} else {
		d->band_silent = 0;
		md_band_smooth(d, s);
		memset(d->peaks, 0, (size_t)n);
		if (d->frames > (uint64_t)d->warmup) {
			/* Require stronger peaks until spectral history fills.
			 */
			float minimum = d->frames <= (uint64_t)d->history_size
					    ? 7.5f
					    : 3.5f;
			md_band_find_peaks(d->peaks, d->ratio, n, minimum);
		}
	}
	for (size_t i = 0; i < d->count;) {
		struct md_channel *c = d->order[i];
		if (c->state == 3 && !c->pinned) {
			md_band_remove(d, i);
		} else {
			for (int j = -2; j <= 2; j++)
				d->peaks[c->bin + j] = 0;
			i++;
		}
	}
	if (!silent && d->frames > (uint64_t)md_frames(d, 5))
		md_band_admit(d, s);
	if (merge && silent) {
		d->noise = 0;
	} else if (merge) {
		float slice[40];
		int length = n < 40 ? n : 40;
		memcpy(slice, s + (n - length) / 2,
		       (size_t)length * sizeof(float));
		for (int i = 1; i < length; i++) {
			float value = slice[i];
			int j = i;
			while (j && slice[j - 1] > value) {
				slice[j] = slice[j - 1];
				j--;
			}
			slice[j] = value;
		}
		d->noise = slice[length / 2];
	}
	for (size_t i = 0; i < d->count; i++) {
		struct md_channel *c = d->order[i];
		c->changed = 0;
		if (d->mode == 1) {
			/* Wait for the centered sinc's effective main lobe, not
			 * the whole zero-padded FFT aperture. */
			uint64_t valid =
			    (d->geometry.fft_size / 2 +
			     (size_t)(d->geometry.sample_rate * .020f) +
			     d->geometry.hop_size - 1) /
			    d->geometry.hop_size;
			if (c->next_frame < valid)
				c->next_frame = valid;
		}
		if (c->next_frame <= d->frames)
			d->jobs[jobs++] = c;
	}
	md_parallel_run(d, jobs);
	md_band_select(d);
	sort_channels(d);
}

void md_band_frame(struct morsedec_decoder *d, const float *s)
{
	md_band_process(d, s, 0);
}

void md_band_silence(struct morsedec_decoder *d)
{
	md_band_process(d, d->power, 1);
}

/* With no channels, silent hops only advance time and update history flags. */
void md_band_idle(struct morsedec_decoder *d, uint64_t frames)
{
	if (!frames)
		return;
	size_t bins = (size_t)d->bins;
	size_t rows = (size_t)d->history_size;
	size_t length = (size_t)(frames < rows ? frames : rows);
	size_t start = (d->frames + 1) % rows;
	size_t first = rows - start;
	if (first > length)
		first = length;
	memset(d->history_silent + start, 1, first);
	memset(d->history_silent, 1, length - first);
	if (!d->band_silent) {
		memset(d->power, 0, bins * sizeof(*d->power));
		memset(d->smooth, 0, bins * sizeof(*d->smooth));
		memset(d->ratio, 0, bins * sizeof(*d->ratio));
		memset(d->peaks, 0, bins * sizeof(*d->peaks));
		d->band_silent = 1;
	}
	uint64_t period = (uint64_t)d->merge_period;
	if (frames >= period - d->frames % period)
		d->noise = 0;
	d->frames += frames;
}

void md_band_select(struct morsedec_decoder *d)
{
	/* Compare absolute spectral power: differently aged normalization
	 * floors must not promote a weak noise channel over a real signal. */
	if (!d->current || !d->current->pinned) {
		struct md_channel *best = NULL, *tentative = NULL;
		for (size_t i = 0; i < d->count; i++) {
			struct md_channel *c = d->order[i];
			if (c->state == 1 && c->age < md_frames(d, 140) &&
			    (!best || c->power > best->power))
				best = c;
			if (c->state == 0 &&
			    (c->preview.count || c->message.count) &&
			    (!tentative || c->power > tentative->power))
				tentative = c;
		}
		if (best && (!d->current || d->current->state == 0 ||
			     best->power > 4 * d->current->power))
			d->current = best;
		else if (tentative && (!d->current || d->current->state == 0))
			d->current = tentative;
	}
}

void md_channel_replay(const struct morsedec_decoder *d, struct md_channel *c)
{
	for (int replay = 0; replay < 4 && c->next_frame <= d->frames;
	     replay++) {
		uint64_t number = c->next_frame++;
		size_t row = number % (uint64_t)d->history_size;
		const float *frame = d->history_silent[row]
					 ? d->zero_spectrum
					 : d->history + row * (size_t)d->bins;
		md_signal_frame(d, c, frame, number, d->history_silent[row]);
	}
}
