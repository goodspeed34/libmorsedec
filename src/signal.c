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

_Static_assert(!(MD_TIME_MAX & (MD_TIME_MAX - 1)),
	       "Signal history depth must be a power of two");

void md_filter_init(struct md_filter *f, int n)
{
	memset(f, 0, sizeof(*f));
	f->n = n;
}

static inline float md_filter_extremum(float x, float y, int maximum)
{
	/* Signal-filter samples are nonnegative; keep the general fallback for
	 * signed zero, negative values and NaNs. */
	if (x > 0 && y > 0)
		return maximum ? (x > y ? x : y) : (x < y ? x : y);
	return md_extremum(x, y, maximum);
}

/* Block suffix extrema: constant amortized work and first-value priming. */
float md_extreme(struct md_filter *f, float x, int maximum)
{
	int n = f->n;

	if (!f->primed) {
		for (int i = 0; i < n; i++)
			f->ring[i] = x;
		f->pos = n - 1;
		f->acc = x;
		f->primed = 1;
		return x;
	}
	f->ring[++f->pos] = x;
	if (f->pos == 2 * n - 1) {
		float acc = x;

		for (int i = n - 2; i >= 0; i--) {
			f->ring[i] = acc;
			acc = md_filter_extremum(acc, f->ring[i + n], maximum);
		}
		f->acc = x;
		f->pos -= n;
		return acc;
	}
	f->acc = md_filter_extremum(f->acc, x, maximum);
	return md_filter_extremum(f->acc, f->ring[f->pos - n], maximum);
}

/* Compensated binary32 summation bounds cancellation in sliding means. */
static void md_filter_add(struct md_filter *f, float value)
{
	float delta = value - f->correction;
	float next = f->sum + delta;
	f->correction = (next - f->sum) - delta;
	f->sum = next;
}

float md_average(struct md_filter *f, float x)
{
	f->ring[f->pos] = x;
	if (!f->pos) {
		f->sum = f->correction = 0;
		for (int i = 0; i < f->n; i++)
			md_filter_add(f, f->ring[i]);
	} else {
		md_filter_add(f, -f->acc);
		md_filter_add(f, x);
	}
	if (++f->pos == f->n)
		f->pos = 0;
	f->acc = f->ring[f->pos];
	return f->sum / f->n;
}

void md_channel_init(struct morsedec_decoder *d, struct md_channel *c, int bin)
{
	c->state = c->age = c->last_signal = c->pinned = c->changed = 0;
	c->bin = bin;
	c->used = 1;
	c->id = ++d->next_id;
	c->next_frame = d->frames > (uint64_t)d->history_size
			    ? d->frames - d->history_size + 1
			    : 1;
	c->offset = c->floor = c->envelope = c->strength = 0;
	c->probability = c->square = c->power = 0;
	c->mean_length = c->carrier = c->quiet = 0;
	c->silent_run = 0;
	memset(c->memory, 0, sizeof(c->memory));
	c->memory_pos = 0;
	md_filter_init(&c->floor_max, md_frames(d, 11));
	md_filter_init(&c->floor_min, md_frames(d, 51));
	md_filter_init(&c->env_avg, md_frames(d, 71));
	md_filter_init(&c->peak_hold, md_frames(d, 141));
	md_filter_init(&c->max_short, md_frames(d, 17));
	md_filter_init(&c->thr_avg, md_frames(d, 9));
	md_filter_init(&c->thr_min, md_frames(d, 111));
	md_stats_init(d, &c->stats);
	c->seg.step = 0;
	md_segment_init(d, c);
	md_word_reset(d, &c->word);
	c->message.count = c->preview.count = 0;
}

static inline float *md_signal_history(struct md_channel *c, unsigned int delay)
{
	return c->memory[(c->memory_pos + delay) & (MD_TIME_MAX - 1)];
}

static int md_signal_idle_ready(const struct morsedec_decoder *d,
				const struct md_channel *c)
{
	return c->silent_run >= (unsigned int)d->silent_channel_limit &&
	       !c->carrier && c->quiet == md_frames(d, 100);
}

static void md_signal_state_step(const struct morsedec_decoder *d,
				 struct md_channel *c, uint64_t previous_decode)
{
	if (c->state == 0) {
		if (c->stats.trained || c->pinned) {
			c->state = 1;
			c->age = 0;
		} else if (c->carrier != c->last_signal) {
			c->last_signal = c->carrier;
			c->age = 0;
		} else if (++c->age > md_frames(d, 500) && !c->pinned) {
			c->state = c->last_signal ? 2 : 3;
			c->age = 0;
		}
	} else if (c->state == 1) {
		c->age = c->changed || c->decode_frame > previous_decode
			     ? 0
			     : c->age + 1;
		if (c->age > md_frames(d, 1000) && !c->pinned)
			c->state = 3;
	} else if (c->state == 2) {
		if (c->pinned) {
			c->state = 1;
			c->age = 0;
		} else if (c->carrier) {
			c->age = 0;
		} else if (++c->age > md_frames(d, 200)) {
			c->state = 3;
		}
	}
}

static inline float md_signal_amplitude_probability(float envelope,
						    float prominence,
						    float threshold)
{
	/* Short marks can be visible before the slow carrier detector locks.
	 * Allow them through at a lower envelope, with the same tonal cap. */
	if (envelope >= .85f) {
		float input = md_max(0.3f, prominence) - threshold;
		input = input > 5    ? 0.9999f
			: input < -5 ? -0.9999f
				     : tanhf(input);
		return 0.5f * input + 0.5f;
	}
	return .003f;
}

static inline float md_signal_key_probability(const struct morsedec_decoder *d,
					      struct md_channel *c,
					      unsigned int delay,
					      float threshold)
{
	const float *key = md_signal_history(c, delay);
	/* Only use amplitude alone on a tracked, weak tone. Peak strength
	 * rejects transient noise. Smoothed power keeps strong marks on the
	 * contrast-based path even while the carrier envelope is building. */
	if (c->strength >= .95f && c->strength < 2.6f && c->envelope >= .55f &&
	    d->ratio[c->bin] >= 3.f && c->power < 16.f * c->floor)
		return md_clamp(.5f + .5f * tanhf(1.6f * (key[0] - 2.f)),
				.00005f, .99995f);

	/* At faster speeds, short marks reach into the inner shoulders.
	 * Blend toward the outer shoulders using the learned speed. */
	float fast = md_clamp((c->stats.speed - 28) / 6, 0, 1);
	float contrast = key[3] + fast * (key[5] - key[3]);
	float confidence = .5f * tanhf(2 * (contrast - logf(8))) + .5f;
	float probability =
	    md_signal_amplitude_probability(c->envelope, key[1], threshold);
	return md_max(.00005f, md_min(probability, confidence));
}

static void md_signal_idle_step(const struct morsedec_decoder *d,
				struct md_channel *c, const float *s,
				float *current, uint64_t frame, int delay_12,
				int delay_13, int delay_14, int threshold_delay,
				int key_delay)
{
	/* Known-zero spectra settle all feature and extrema windows. Carry
	 * their stable values forward, but keep updating filters, confidence
	 * and WFST.
	 */
	float mx = md_extreme(&c->floor_max, d->noise, 1);
	float mn = md_extreme(&c->floor_min, mx, 0);
	float v, input;
	c->floor = d->floor_decay * c->floor + (1 - d->floor_decay) * mn;
	if (c->floor == 0)
		c->floor = d->noise;
	if (c->floor < 1e-20f)
		c->floor = s[c->bin];
	c->power = d->band_decay * c->power + (1 - d->band_decay) * s[c->bin];
	memcpy(current, md_signal_history(c, 1), sizeof(c->memory[0]));
	c->envelope = md_average(&c->env_avg, 0);
	c->carrier = c->envelope > 1.3f;
	c->quiet = c->carrier ? 0 : c->quiet + (c->quiet < md_frames(d, 100));
	c->strength = md_extreme(&c->peak_hold, c->envelope, 1);
	v = md_average(&c->thr_avg, md_extreme(&c->max_short, 0, 1));
	current[4] = 0.4f * md_max(v - 0.8f, 0) + 0.8f;
	if (md_signal_history(c, (unsigned int)delay_13)[2] <
		md_max(md_signal_history(c, (unsigned int)delay_12)[2],
		       md_signal_history(c, (unsigned int)delay_14)[2]) ||
	    md_signal_history(c, 1)[4] > 3 ||
	    md_signal_history(c, (unsigned int)delay_13)[2] <=
		0.5f * (md_signal_history(c, 1)[6] + 3))
		input = 3;
	else
		input =
		    md_min(3, 0.35f * md_max(md_signal_history(
						 c, (unsigned int)delay_14)[1] -
						 0.8f,
					     0) +
				  0.8f);
	v = md_max(md_extreme(&c->thr_min, input, 0),
		   md_signal_history(c, (unsigned int)threshold_delay)[4]);
	current[6] = v;
	c->probability = md_signal_key_probability(d, c, key_delay, v);
	if (c->probability > 0.8f) {
		int n = c->mean_length;
		float delayed =
		    md_signal_history(c, (unsigned int)key_delay)[0];
		c->square = (c->square * n + delayed * delayed) / (n + 1);
		if (n < md_frames(d, 2048))
			c->mean_length++;
	}
	uint64_t previous_decode = c->decode_frame;
	c->seg.step = frame;
	md_segment_step(d, c, c->envelope < 1.3f, c->probability, 0);
	md_wfst_preview(d, c);
	md_signal_state_step(d, c, previous_decode);
}

void md_signal_frame(const struct morsedec_decoder *d, struct md_channel *c,
		     const float *s, uint64_t frame, int silent)
{
	float shape[21], shoulder, outer;
	float mx, mn, amp, prom, sample, v, input;
	float *current;
	int old_carrier = c->carrier;
	int found = 0, offset = 0;
	int delay_1 = md_frames(d, 1), delay_2 = md_frames(d, 2);
	int delay_12 = md_frames(d, 12), delay_13 = md_frames(d, 13);
	int delay_14 = md_frames(d, 14), threshold_delay = md_frames(d, 10);
	int key_delay = md_frames(d, 23);
	if (silent) {
		if (c->silent_run < (unsigned int)d->silent_channel_limit)
			c->silent_run++;
	} else {
		c->silent_run = 0;
	}

	/* Rotate the history head instead of shifting every retained row. */
	c->memory_pos = (c->memory_pos - 1) & (MD_TIME_MAX - 1);
	current = md_signal_history(c, 0);
	if (silent && md_signal_idle_ready(d, c)) {
		md_signal_idle_step(d, c, s, current, frame, delay_12, delay_13,
				    delay_14, threshold_delay, key_delay);
		return;
	}

	/* Track an undilated power maximum behind a peakiness gate. */
	for (int off = -2; off <= 2; off++) {
		int i = c->bin + off;
		if (d->ratio[i] > 7.5f && s[i] > s[i - 1] && s[i] > s[i + 1]) {
			found = 1;
			offset = off;
			break;
		}
	}
	if (found) {
		int move;
		c->offset =
		    d->band_decay * c->offset + (1 - d->band_decay) * offset;
		move = (int)nearbyint(c->offset);
		c->bin += move;
		c->offset -= move;
	}
	if (c->bin < 10)
		c->bin = 10;
	if (c->bin > d->bins - 11)
		c->bin = d->bins - 11;
	c->power = d->band_decay * c->power + (1 - d->band_decay) * s[c->bin];
	mx = md_extreme(&c->floor_max, d->noise, 1);
	mn = md_extreme(&c->floor_min, mx, 0);
	c->floor = d->floor_decay * c->floor + (1 - d->floor_decay) * mn;
	if (c->floor == 0)
		c->floor = d->noise;
	if (c->floor < 1e-20f)
		c->floor = s[c->bin];
	float inverse_floor = 1.f / (c->floor + 1e-12f);
	for (int i = 0; i < 21; i++)
		shape[i] = s[c->bin + i - 10] * inverse_floor;
	/* Combine five pair powers before taking each log. A binary64 product
	 * covers the full range of five finite binary32 factors. */
	double pair[7];
	for (int i = 4; i <= 10; i++)
		pair[i - 4] = shape[10 - i] * shape[10 + i] + 1e-12f;
	double middle = pair[2] * pair[3] * pair[4];
	shoulder = (float)log(pair[0] * pair[1] * middle);
	outer = (float)log(middle * pair[5] * pair[6]);
	amp = sqrtf(shape[10]);
	prom = md_max(0, amp - expf(shoulder / 16));
	/* Bound threshold adaptation on nearly noiseless signals. Otherwise
	 * tiny floor estimates give long marks enough leverage to hide the
	 * following shorter marks, despite their ample absolute SNR. */
	prom = md_min(prom, 140);

	/* Delay taps and filter lengths are expressed in physical time. */
	current[0] = amp;
	current[1] = prom;
	/* Dimensionless log power contrast against ten shoulder bins. */
	float center_log = logf(shape[10] + 1e-12f);
	current[3] = center_log - shoulder / 10;
	current[5] = center_log - outer / 10;
	sample = md_min(md_signal_history(c, delay_1)[1],
			md_max(md_signal_history(c, delay_2)[1], prom));
	current[2] = sample;
	c->envelope = md_average(&c->env_avg, sample);
	c->carrier = c->envelope > (old_carrier ? 1.0f : 1.3f);
	c->quiet = c->carrier ? 0 : c->quiet + (c->quiet < md_frames(d, 100));
	c->strength = md_extreme(&c->peak_hold, c->envelope, 1);
	v = md_average(&c->thr_avg, md_extreme(&c->max_short, sample, 1));
	current[4] = 0.4f * md_max(v - 0.8f, 0) + 0.8f;
	if (md_signal_history(c, delay_13)[2] <
		md_max(md_signal_history(c, delay_12)[2],
		       md_signal_history(c, delay_14)[2]) ||
	    md_signal_history(c, 1)[4] > 3 ||
	    md_signal_history(c, delay_13)[2] <=
		0.5f * (md_signal_history(c, 1)[6] + 3))
		input = 3;
	else
		input = md_min(
		    3, 0.35f * md_max(md_signal_history(c, delay_14)[1] - 0.8f,
				      0) +
			   0.8f);
	v = md_max(md_extreme(&c->thr_min, input, 0),
		   md_signal_history(c, threshold_delay)[4]);
	current[6] = v;
	c->probability = md_signal_key_probability(d, c, key_delay, v);
	if (c->probability > 0.8f) {
		int n = c->mean_length;
		float delayed = md_signal_history(c, key_delay)[0];
		c->square = (c->square * n + delayed * delayed) / (n + 1);
		if (n < md_frames(d, 2048))
			c->mean_length++;
	}
	/* Lattice lookahead may delay publication while symbol evidence
	 * advances. */
	uint64_t previous_decode = c->decode_frame;
	c->seg.step = frame;
	md_segment_step(d, c, c->envelope < 1.3f, c->probability,
			old_carrier && !c->carrier);
	if (c->stats.learning && c->quiet == md_frames(d, 75))
		md_stats_commit(d, c, NULL, 0, 1);
	md_wfst_preview(d, c);
	md_signal_state_step(d, c, previous_decode);
}
