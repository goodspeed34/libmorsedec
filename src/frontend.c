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

int md_frontend_init(struct morsedec_decoder *d)
{
	size_t n = d->geometry.fft_size;
	double sum = 0, narrow_sum = 0;

	d->audio = calloc(n, sizeof(*d->audio));
	d->silent_samples = n;
	d->window = calloc(n, 2 * sizeof(*d->window));
	if (d->iq) {
		d->quadrature = calloc(n, sizeof(*d->quadrature));
		d->fft_iq = fftwf_alloc_complex(n);
	} else {
		d->fft_input = fftwf_alloc_real(n);
	}
	d->fft_output = fftwf_alloc_complex(d->iq ? n : n / 2 + 1);
	if (!d->audio || !d->window || !d->fft_output ||
	    (d->iq ? !d->quadrature || !d->fft_iq : !d->fft_input))
		return md_fail(ENOMEM);
	for (size_t i = 0; i < n; i++) {
		double x = 2 * MD_PI * (double)i / (double)n;
		double a = 2 * MD_PI * 25 * ((double)i - (double)n / 2) /
			   d->geometry.sample_rate;
		double sinc = fabs(a) < 1e-12 ? 1 : sin(a) / a;
		double taper = 0.42 - 0.5 * cos(x) + 0.08 * cos(2 * x);

		d->window[i] = taper * sinc;
		sum += d->window[i];
		a *= 21.0 / 25.0;
		sinc = fabs(a) < 1e-12 ? 1 : sin(a) / a;
		d->window[n + i] = taper * sinc;
		narrow_sum += d->window[n + i];
	}
	if (fabs(sum) < 1e-12 || fabs(narrow_sum) < 1e-12)
		return md_fail(EINVAL);
	/* Match centered-tone gain so switching windows preserves the power
	 * calibration used by the channel and spectral histories. */
	double narrow_scale =
	    (8000.0 / d->geometry.sample_rate) * (sum / narrow_sum);
	for (size_t i = 0; i < n; i++) {
		d->window[i] *= 8000.0 / d->geometry.sample_rate;
		d->window[n + i] *= narrow_scale;
	}
	if (d->iq)
		d->plan = fftwf_plan_dft_1d((int)n, d->fft_iq, d->fft_output,
					    FFTW_FORWARD, FFTW_ESTIMATE);
	else
		d->plan = fftwf_plan_dft_r2c_1d((int)n, d->fft_input,
						d->fft_output, FFTW_ESTIMATE);
	return d->plan ? MORSEDEC_SUCCESS : md_fail(ENOMEM);
}

/* Split the sample ring into disjoint contiguous spans before windowing.
 * Unaligned loads also cover arbitrary hop sizes; tails never read past n.
 */
static void md_window_audio(float *restrict out, const float *restrict audio,
			    const float *restrict window, size_t n)
{
	size_t i = 0;
	for (; i + 4 <= n; i += 4)
		simde_mm_storeu_ps(
		    out + i, simde_mm_mul_ps(simde_mm_loadu_ps(audio + i),
					     simde_mm_loadu_ps(window + i)));
	for (; i < n; i++)
		out[i] = audio[i] * window[i];
}

static void md_window_iq(fftwf_complex *restrict out,
			 const float *restrict in_i, const float *restrict in_q,
			 const float *restrict window, size_t n)
{
	size_t i = 0;
	for (; i + 4 <= n; i += 4) {
		simde__m128 w = simde_mm_loadu_ps(window + i);
		simde__m128 re =
		    simde_mm_mul_ps(simde_mm_loadu_ps(in_i + i), w);
		simde__m128 im =
		    simde_mm_mul_ps(simde_mm_loadu_ps(in_q + i), w);
		simde_mm_storeu_ps(out[i], simde_mm_unpacklo_ps(re, im));
		simde_mm_storeu_ps(out[i + 2], simde_mm_unpackhi_ps(re, im));
	}
	for (; i < n; i++) {
		out[i][0] = in_i[i] * window[i];
		out[i][1] = in_q[i] * window[i];
	}
}

static int md_frontend_power(float *restrict power,
			     fftwf_complex *restrict bins, int count,
			     float scale)
{
	int i = 0, nonzero = 0;
#if defined(SIMDE_X86_SSE_NATIVE) && !defined(__FMA__) && FLT_EVAL_METHOD == 0
	simde__m128 scale4 = simde_mm_set1_ps(scale);
	simde__m128 maximum = simde_mm_set1_ps(FLT_MAX);
	simde__m128 zero = simde_mm_setzero_ps();
	for (; i <= count - 4; i += 4) {
		simde__m128 ab = simde_mm_loadu_ps(bins[i]);
		simde__m128 cd = simde_mm_loadu_ps(bins[i + 2]);
		simde__m128 re =
		    simde_mm_shuffle_ps(ab, cd, SIMDE_MM_SHUFFLE(2, 0, 2, 0));
		simde__m128 im =
		    simde_mm_shuffle_ps(ab, cd, SIMDE_MM_SHUFFLE(3, 1, 3, 1));
		simde__m128 square = simde_mm_add_ps(simde_mm_mul_ps(re, re),
						     simde_mm_mul_ps(im, im));
		simde__m128 p = simde_mm_mul_ps(square, scale4);
		simde__m128 value =
		    simde_mm_and_ps(p, simde_mm_cmple_ps(p, maximum));
		simde_mm_storeu_ps(power + i, value);
		nonzero |=
		    simde_mm_movemask_ps(simde_mm_cmpgt_ps(value, zero)) != 0;
	}
#endif
	for (; i < count; i++) {
		float re = bins[i][0], im = bins[i][1];
		float p = (re * re + im * im) * scale;
		power[i] = md_finite(p) && p <= FLT_MAX ? p : 0;
		nonzero |= power[i] != 0;
	}
	return nonzero;
}

static const float *md_frontend_window(const struct morsedec_decoder *d)
{
	float strongest = 0;

	/* Keep the wider response until the noise floor is known, or if a
	 * strong channel can benefit from sharper keying edges. Peakiness
	 * catches strong signals before the carrier envelope fills. */
	if (d->noise <= 0)
		return d->window;
	for (size_t i = 0; i < d->count; i++) {
		const struct md_channel *c = d->order[i];
		if (c->strength >= 2.2f || d->ratio[c->bin] >= 20.f)
			return d->window;
		strongest = md_max(strongest, c->strength);
	}
	return strongest >= .1f ? d->window + d->geometry.fft_size : d->window;
}

void md_frontend_frame(struct morsedec_decoder *d)
{
	size_t n = d->geometry.fft_size;

	if (d->silent_samples == n) {
		md_band_silence(d);
		return;
	}

	const float *window = md_frontend_window(d);
	size_t split = n - d->sample_pos;
	if (d->iq) {
		md_window_iq(d->fft_iq, d->audio + d->sample_pos,
			     d->quadrature + d->sample_pos, window, split);
		md_window_iq(d->fft_iq + split, d->audio, d->quadrature,
			     window + split, n - split);
	} else {
		md_window_audio(d->fft_input, d->audio + d->sample_pos, window,
				split);
		md_window_audio(d->fft_input + split, d->audio, window + split,
				n - split);
	}
	fftwf_execute(d->plan);
	/* A complex exponential has twice the FFT amplitude of a real
	 * sinusoid with the same peak amplitude. Match the audio scale.
	 * Negative FFTW bins live at the end of the complex output. */
	float scale = d->iq ? 0.00025f : 0.001f;
	int first = d->first_bin;
	int nonzero = 0;
	if (first < 0) {
		int negative = -first < d->bins ? -first : d->bins;
		nonzero |= md_frontend_power(
		    d->power, d->fft_output + (int)n + first, negative, scale);
		nonzero |= md_frontend_power(d->power + negative, d->fft_output,
					     d->bins - negative, scale);
	} else {
		nonzero = md_frontend_power(d->power, d->fft_output + first,
					    d->bins, scale);
	}
	if (nonzero)
		md_band_frame(d, d->power);
	else
		md_band_silence(d);
}
