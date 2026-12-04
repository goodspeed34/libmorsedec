/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Soft observations, independent convergence, bounded storage and lifecycle. */
#include "internal.h"
#include "codes.h"
#include "wfst_graph.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>

static int md_allocation_guard;
static uint64_t md_frame_count;
static double md_latency;
static clock_t md_decode_time;

#ifdef MD_WRAP_ALLOC
void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void __real_free(void *);

void *__wrap_malloc(size_t size)
{
	assert(!md_allocation_guard);
	return __real_malloc(size);
}
void *__wrap_calloc(size_t n, size_t size)
{
	assert(!md_allocation_guard);
	return __real_calloc(n, size);
}
void *__wrap_realloc(void *p, size_t size)
{
	assert(!md_allocation_guard);
	return __real_realloc(p, size);
}
void __wrap_free(void *p)
{
	assert(!md_allocation_guard);
	__real_free(p);
}
#endif

static struct morsedec_decoder *md_direct(uint32_t rate, size_t hop)
{
	struct morsedec_config config;
	md_config_init(&config);
	config.max_channels = 1;
	config.sample_rate = rate;
	config.hop_size = hop;
	struct morsedec_decoder *d = md_new_with_threads(&config, 1);
	assert(d && md_pin_frequency(d, 700));
	return d;
}

static void md_frames_feed(struct morsedec_decoder *d, double p, int count)
{
	md_allocation_guard = 1;
	for (int i = 0; i < count; i++) {
		if (p > .5)
			d->current->quiet = 0;
		else if (d->current->quiet < md_frames(d, 100))
			d->current->quiet++;
		md_wfst_advance(d, d->current, p, d->current->wfst.tick + 1, 0);
		if (d->current->quiet == md_frames(d, 75))
			md_stats_commit(d, d->current, NULL, 0, 1);
	}
	md_allocation_guard = 0;
	md_frame_count += (uint64_t)count;
}

static void md_pattern_feed(struct morsedec_decoder *d, const char *code,
			    int dot)
{
	for (size_t i = 0; code[i]; i++) {
		md_frames_feed(d, .999, code[i] == '.' ? dot : 3 * dot);
		if (code[i + 1])
			md_frames_feed(d, .001, dot);
	}
}

static const char *md_code_find(unsigned char ch)
{
	for (size_t i = 0; i < sizeof(md_codes) / sizeof(md_codes[0]); i++)
		if (md_codes[i].text[0] == ch && !md_codes[i].text[1])
			return md_codes[i].pattern;
	assert(0);
	return NULL;
}

static void md_text_check(struct morsedec_decoder *d, const char *expected)
{
	char text[128];
	size_t required;
	assert(md_get_text(d, 0, text, sizeof(text), &required));
	if (strncmp(text, expected, strlen(expected)))
		fprintf(stderr, "expected %s, got %s\n", expected, text);
	assert(!strncmp(text, expected, strlen(expected)));
	for (size_t i = strlen(expected); text[i]; i++)
		assert(text[i] == ' ');
}

static void md_pattern_check(const char *code, const char *expected, size_t hop,
			     int trailing)
{
	struct morsedec_decoder *d = md_direct(8000, hop);
	struct md_channel *c = d->current;
	int dot = (int)floor(exp(c->stats.mean[0]) / d->tick_scale + .5);
	clock_t start = clock();
	md_frames_feed(d, .001, 20);
	md_pattern_feed(d, code, dot);
	if (trailing) {
		uint64_t mark_tick = c->wfst.tick;
		uint64_t emitted = 0;
		for (int i = 0; i < md_frames(d, 300); i++) {
			md_frames_feed(d, .001, 1);
			if (!emitted && c->wfst.text_commits)
				emitted = c->wfst.tick - mark_tick;
		}
		if (!emitted)
			fprintf(stderr,
				"no streaming output for %s (%s), hop %zu, %d "
				"tokens\n",
				code, expected, hop, c->wfst.count);
		assert(emitted);
		if (emitted * d->geometry.frame_seconds > md_latency)
			md_latency = emitted * d->geometry.frame_seconds;
		md_text_check(d,
			      expected); /* Output must precede explicit EOF. */
	}
	md_allocation_guard = 1;
	md_wfst_flush(d, c);
	md_allocation_guard = 0;
	md_text_check(d, expected);
	uint64_t acoustic = c->wfst.acoustic_commits,
		 text = c->wfst.text_commits;
	md_allocation_guard = 1;
	md_wfst_flush(d, c);
	md_allocation_guard = 0;
	assert(c->wfst.acoustic_commits == acoustic &&
	       c->wfst.text_commits == text);
	assert(!c->wfst.recoveries);
	/* Bounded text-prefix decisions may occur before acoustic convergence.
	 * Clean symbols must not require a physical-history pressure fallback.
	 */
	assert(c->wfst.forced_decisions == c->lattice.forced_commits);
	md_decode_time += clock() - start;
	md_delete(d);
}

static uint16_t md_label(const char *text)
{
	for (int i = 1; i < MD_WFST_GRAPH_SYMBOLS; i++)
		if (!strcmp(text, md_wfst_symbols[i]))
			return (uint16_t)i;
	assert(0);
	return 0;
}

/* Construct live competing histories, without depending on beam score tuning.
 */
static uint32_t md_history_fixture(struct md_wfst_decoder *w, uint32_t parent,
				   struct md_wfst_event event)
{
	uint32_t id;
	if (w->free_head) {
		id = w->free_head;
		w->free_head = w->history[id].next;
	} else {
		id = w->fresh_head++;
		assert(id < MD_WFST_HISTORY);
	}
	w->free_count--;
	w->history_high = id;
	w->history[id] =
	    (struct md_wfst_history){.event = event,
				     .parent = parent,
				     .depth = w->history[parent].depth + 1};
	return id;
}

static void md_convergence_check(void)
{
	struct morsedec_decoder *d = md_direct(8000, 85);
	struct md_channel *c = d->current;
	struct md_wfst_decoder *w = &c->wfst;
	w->acquisition_active = 0;
	uint32_t mark = md_history_fixture(
	    w, 0,
	    (struct md_wfst_event){.start = 1, .ordinal = 5, .duration = 5});
	uint32_t gap = md_history_fixture(
	    w, mark,
	    (struct md_wfst_event){.start = 6, .ordinal = 10, .duration = -5});
	uint32_t e = md_history_fixture(
	    w, 0,
	    (struct md_wfst_event){
		.ordinal = 5, .output_label = md_label("E"), .domain = 1});
	uint32_t t = md_history_fixture(
	    w, 0,
	    (struct md_wfst_event){
		.ordinal = 5, .output_label = md_label("T"), .domain = 1});
	w->count = 2;
	w->tokens[0][0].history[0] = gap;
	w->tokens[0][0].history[1] = e;
	w->tokens[0][1] = w->tokens[0][0];
	w->tokens[0][1].history[1] = t;
	md_allocation_guard = 1;
	md_wfst_check_convergence(d, c);
	md_allocation_guard = 0;
	assert(w->acoustic_commits == 2 && !w->text_commits);
	assert(c->stats.acquisition_marks == 1 && c->stats.committed_end == 10);
	assert(!c->message.count);
	w->count = 1;
	md_allocation_guard = 1;
	md_wfst_check_convergence(d, c);
	md_wfst_check_convergence(d, c);
	md_allocation_guard = 0;
	assert(w->text_commits == 1 && w->acoustic_commits == 2);
	assert(w->free_count == MD_WFST_HISTORY - 1);
	md_text_check(d, "E");
	md_delete(d);
}

static void md_lattice_score_check(void)
{
	struct morsedec_decoder *d = md_direct(8000, 85);
	struct md_channel *c = d->current;
	struct md_lattice *l = &c->lattice;
	l->node_count = 3;
	l->edge_count = 2;
	l->max_depth = 1;
	l->nodes[0] =
	    (struct md_lattice_node){.first_edge = 0, .edge_count = 2};
	for (int i = 1; i < 3; i++)
		l->nodes[i] =
		    (struct md_lattice_node){.first_edge = MD_LATTICE_NONE,
					     .max_depth = 1,
					     .flags = MD_LATTICE_NODE_FINAL};
	l->edges[0] = (struct md_lattice_edge){.character_label = md_label("E"),
					       .start_frame = 1,
					       .end_frame = 2,
					       .word_space_probability = 2,
					       .to_node = 1,
					       .next_edge = 1};
	l->edges[1] = (struct md_lattice_edge){.character_label = md_label("E"),
					       .start_frame = 1,
					       .end_frame = 2,
					       .acoustic_score = 10,
					       .word_space_probability = .99,
					       .to_node = 2,
					       .next_edge = MD_LATTICE_NONE};
	md_allocation_guard = 1;
	assert(md_word_rescore(d, c, 1) == 1);
	md_allocation_guard = 0;
	/* A forced boundary is a constraint, not a +100 character-path bonus.
	 */
	assert(c->lattice_work.path[0] == 1);
	assert(!c->message.count);
	md_delete(d);
}

static void md_lattice_depth_check(void)
{
	struct morsedec_decoder *d = md_direct(8000, 85);
	struct md_channel *c = d->current;
	struct md_wfst_decoder *w = &c->wfst;
	w->acquisition_active = 0;
	for (int branch = 0; branch < 2; branch++) {
		uint32_t head = 0;
		for (int i = 1; i <= MD_LATTICE_MAX_DEPTH + 1; i++)
			head = md_history_fixture(
			    w, head,
			    (struct md_wfst_event){
				.start = (uint64_t)i,
				.ordinal = (uint64_t)i,
				.output_label = md_label(branch ? "T" : "E"),
				.word_probability = .001,
				.domain = 1});
		w->tokens[0][branch].history[1] = (uint16_t)head;
	}
	w->count = 2;
	md_allocation_guard = 1;
	md_wfst_check_convergence(d, c);
	assert(w->text_commits > 0);
	assert(c->lattice.max_depth <= MD_LATTICE_MAX_DEPTH);
	md_wfst_flush(d, c);
	md_allocation_guard = 0;
	assert(w->text_commits == MD_LATTICE_MAX_DEPTH + 1);
	assert(c->lattice.forced_commits);
	assert(c->lattice.node_count <= MD_LATTICE_MAX_NODES);
	assert(c->lattice.edge_count <= MD_LATTICE_MAX_EDGES);
	assert(c->lattice.max_depth <= MD_LATTICE_MAX_DEPTH);
	assert(w->free_count == MD_WFST_HISTORY - 1);
	md_delete(d);
}

static void md_pressure_check(void)
{
	struct morsedec_decoder *d = md_direct(8000, 85);
	struct md_channel *c = d->current;
	struct md_wfst_decoder *w = &c->wfst;
	w->acquisition_active = 0;
	uint32_t heads[2] = {0};
	/* A 26-byte text window cannot accumulate thousands of live labels.
	 * Exhaust the shared pool through competing physical histories instead.
	 */
	for (int branch = 0; branch < 2; branch++) {
		int count =
		    branch ? MD_WFST_HISTORY / 2 - 1 : MD_WFST_HISTORY / 2 - 2;
		for (int i = 0; i < count; i++)
			heads[branch] = md_history_fixture(
			    w, heads[branch],
			    (struct md_wfst_event){.start = (uint64_t)i * 5 + 1,
						   .ordinal =
						       (uint64_t)(i + 1) * 5,
						   .duration = i % 2 ? -5 : 5});
		uint32_t text = md_history_fixture(
		    w, 0,
		    (struct md_wfst_event){.start = 1,
					   .ordinal = 5,
					   .output_label =
					       md_label(branch ? "T" : "E"),
					   .acoustic_score = branch ? -100 : 0,
					   .word_probability = .001,
					   .domain = 1});
		w->tokens[0][branch].history[0] = (uint16_t)heads[branch];
		w->tokens[0][branch].history[1] = (uint16_t)text;
	}
	assert(!w->free_count);
	w->tick = 20000;
	w->count = 2;
	w->tokens[0][1].accumulated_score = -100;
	md_frames_feed(d, .001, 1);
	assert(w->forced_decisions > c->lattice.forced_commits);
	assert(!w->recoveries && w->text_commits == 1);
	assert(w->free_count == MD_WFST_HISTORY - 1);
	assert(c->message.count == 1 && c->message.chars[0].character == 'E');
	/* Reclaimed nodes remain reusable for normal streaming. */
	md_pattern_feed(d, ".-", 5);
	md_frames_feed(d, .001, 300);
	assert(w->text_commits == 2);
	assert(c->message.chars[c->message.count - 1].character == 'A');
	md_delete(d);
}

static void md_duration_check(void)
{
	struct morsedec_decoder *d = md_direct(8000, 40);
	struct md_channel *c = d->current;
	struct md_wfst_decoder *w = &c->wfst;
	for (int phase = 0; phase < 2; phase++) {
		if (phase) {
			/* Release acquisition without changing STA's variances.
			 * Replay must rebuild even fully materialized tables.
			 */
			c->stats.learning = 0;
			md_frames_feed(d, .001, 1);
			assert(!w->acquisition_active);
		}
		for (int k = 0; k < 5; k++) {
			double survival = 1;
			for (int age = 1; age <= MD_WFST_AGES; age++) {
				md_wfst_prepare_duration(d, c, k, age);
				double cont = w->continuation[k][age];
				double end = w->termination[k][age];
				assert(isfinite(cont) && isfinite(end) &&
				       cont < 0 && end < 0);
				assert(fabs(exp(cont) + exp(end) - 1) < 1e-6);
				if (age <= 10)
					survival *= exp(cont);
			}
			double sigma = sqrt(
			    2 * fmax(c->stats.variance[k], phase ? .04 : .25));
			double expected =
			    erfc(
				(log(10.5 * d->tick_scale) - c->stats.mean[k]) /
				sigma) /
			    erfc((log(.5 * d->tick_scale) - c->stats.mean[k]) /
				 sigma);
			assert(fabs(survival - expected) < 2e-5);
		}
	}

	double previous = w->continuation[0][5];
	c->stats.mean[0] += log(2.0);
	c->stats.dirty = 1;
	md_frames_feed(d, .001, 1);
	md_wfst_prepare_duration(d, c, 0, 5);
	assert(!c->stats.dirty && w->continuation[0][5] > previous);
	/* A saturated state retains full source timing without growing RAM. */
	for (int i = 1; i < MD_WFST_GRAPH_NODES; i++) {
		if (md_wfst_nodes[i].duration_class != 1)
			continue;
		w->tokens[w->bank][0] =
		    (struct md_token){.current_node_id = (uint16_t)i,
				      .frame_age = MD_WFST_AGES,
				      .run_start = 1,
				      .mark_tick = MD_WFST_AGES};
		break;
	}
	w->count = 1;
	w->tick = MD_WFST_AGES;
	md_frames_feed(d, .999, 1);
	assert(w->tokens[w->bank][0].frame_age == MD_WFST_AGES);
	for (int i = 0; i < w->count; i++)
		assert(isfinite(w->tokens[w->bank][i].accumulated_score));
	md_delete(d);
}

static void md_stream_check(void)
{
	struct morsedec_decoder *d = md_direct(8000, 85);
	struct md_channel *c = d->current;
	md_frames_feed(d, .999, 5);
	md_frames_feed(d, .001, 2);
	assert(!c->wfst.text_commits); /* E may still continue into A. */
	md_frames_feed(d, .001, 3);
	md_allocation_guard = 1;
	md_wfst_advance(d, c, .999, c->wfst.tick + 1, 1);
	md_allocation_guard = 0;
	md_frames_feed(d, .999, 14);
	md_frames_feed(d, .001, 300);
	md_text_check(d, "A");
	assert(c->message.chars[0].low_snr);
	uint64_t commits = c->wfst.text_commits;
	md_frames_feed(d, .001, MD_WFST_AGES * 2);
	assert(c->wfst.text_commits == commits);
	md_frames_feed(d, NAN, 1);
	md_frames_feed(d, INFINITY, 1);
	md_frames_feed(d, 0, 1);
	md_frames_feed(d, 1, 1);
	uint64_t tick = c->wfst.tick;
	md_wfst_advance(d, c, .999, tick, 0);
	assert(c->wfst.tick == tick);
	c->wfst.count = 0;
	md_frames_feed(d, .001, 1);
	assert(c->wfst.recoveries == 1 && c->wfst.count == 1);
	md_text_check(d, "A");
	md_delete(d);
}

static void md_sentence_check(void)
{
	struct morsedec_decoder *d = md_direct(8000, 85);
	const char *text = "TEST SOS";
	for (size_t i = 0; text[i]; i++) {
		if (text[i] == ' ')
			continue;
		md_pattern_feed(d, md_code_find((unsigned char)text[i]), 5);
		if (text[i + 1])
			md_frames_feed(d, .001, text[i + 1] == ' ' ? 35 : 15);
	}
	md_frames_feed(d, .001, 300);
	md_text_check(d, text);
	const struct md_message *m = &d->current->message;
	assert(m->count == 7);
	for (size_t i = 1; i < m->count; i++)
		assert(m->chars[i].ordinal > m->chars[i - 1].ordinal);
	assert(m->chars[3].word_space_probability > .5);
	assert(d->current->stats.trained && !d->current->wfst.forced_decisions);
	md_delete(d);
}

/* Initial timing can be wrong; calibration must recover the first word too. */
static void md_acquisition_check(void)
{
	struct morsedec_decoder *d;
	const int dots[] = {3, 5, 8, 9};
	for (size_t speed = 0; speed < sizeof(dots) / sizeof(dots[0]);
	     speed++) {
		d = md_direct(8000, 85);
		int dot = dots[speed];
		const char *text = "R TNX FER";
		for (size_t i = 0; text[i]; i++) {
			if (text[i] == ' ')
				continue;
			md_pattern_feed(d, md_code_find((unsigned char)text[i]),
					dot);
			if (text[i + 1])
				md_frames_feed(d, .001,
					       text[i + 1] == ' ' ? 7 * dot
								  : 3 * dot);
		}
		md_frames_feed(d, .001, 300);
		md_allocation_guard = 1;
		md_wfst_flush(d, d->current);
		md_allocation_guard = 0;
		md_text_check(d, text);
		assert(d->current->wfst.acquisition_replays ==
		       1u + d->current->stats.acquisition_seeded);
		assert(!d->current->wfst.forced_decisions);
		md_delete(d);
	}

	/* Acquisition is bounded even when a pinned carrier stays quiet first.
	 */
	d = md_direct(8000, 85);
	md_frames_feed(d, .001, MD_WFST_ACQUISITION + 123);
	assert(d->current->wfst.acquisition_drops == 123);
	assert(!d->current->wfst.text_commits);
	md_pattern_feed(d, ".", 5);
	md_frames_feed(d, .001, 300);
	md_text_check(d, "E");
	assert(d->current->wfst.acquisition_replays == 1);
	assert(d->current->stats.acquisition_marks == 1);
	assert(d->current->stats.count == 1);
	assert(!d->current->wfst.acquisition_count);
	md_delete(d);
}

static void md_audio_feed(struct morsedec_decoder *d, uint64_t *position,
			  size_t count, int mark)
{
	float samples[257];
	while (count) {
		size_t n = count < 257 ? count : 257;
		for (size_t i = 0; i < n; i++)
			samples[i] =
			    mark ? (float)(.3 * cos(2 * MD_PI * 700 *
						    (double)(*position + i) /
						    d->config.sample_rate))
				 : 0;
		md_allocation_guard = 1;
		assert(md_process(d, samples, n));
		md_allocation_guard = 0;
		*position += n;
		count -= n;
	}
}

static void md_audio_check(uint32_t rate, const char *text)
{
	struct morsedec_decoder *d = md_direct(rate, 0);
	uint64_t position = 0;
	size_t dot = rate * 3 / 50; /* 20 WPM, without an initial speed hint. */
	md_audio_feed(d, &position, 3 * rate, 0);
	for (size_t i = 0; text[i]; i++) {
		if (text[i] == ' ')
			continue;
		const char *code = md_code_find((unsigned char)text[i]);
		for (size_t j = 0; code[j]; j++) {
			md_audio_feed(d, &position,
				      code[j] == '.' ? dot : 3 * dot, 1);
			if (code[j + 1])
				md_audio_feed(d, &position, dot, 0);
		}
		if (text[i + 1])
			md_audio_feed(d, &position,
				      text[i + 1] == ' ' ? 7 * dot : 3 * dot,
				      0);
	}
	md_allocation_guard = 1;
	assert(md_flush(d));
	md_allocation_guard = 0;
	md_text_check(d, text);
	md_delete(d);
}

static void md_slow_start_check(void)
{
	enum { LEAD = 8000, DOT = 800, HOP = 85, DEADLINE = LEAD + 17 * DOT };
	struct morsedec_config config;
	md_config_init(&config);
	config.sample_rate = 8000;
	morsedec_decoder_t *d = md_new_with_threads(&config, 1);
	assert(d);

	/* CQ at 12 WPM, with a 550 Hz tone between FFT bins. */
	const int marks[][2] = {{0, 3},	  {4, 5},   {6, 9},   {10, 11},
				{14, 17}, {18, 21}, {22, 23}, {24, 27}};
	for (int offset = 0; offset < 40000; offset += HOP) {
		int16_t samples[HOP];
		for (int i = 0; i < HOP; i++) {
			int n = offset + i;
			int mark = 0;
			for (size_t j = 0; j < sizeof(marks) / sizeof(*marks);
			     j++)
				mark |= n >= LEAD + DOT * marks[j][0] &&
					n < LEAD + DOT * marks[j][1];
			samples[i] = mark ? (int16_t)lrint(
						9830 * cos(2 * MD_PI * 550 * n /
							   config.sample_rate))
					  : 0;
		}
		md_allocation_guard = 1;
		assert(md_process_s16(d, samples, HOP));
		md_allocation_guard = 0;
		if (offset < DEADLINE && offset + HOP >= DEADLINE) {
			md_text_check(d, "C");
			assert(d->current->stats.acquisition_seeded);
		}
	}
	assert(md_flush(d));
	md_text_check(d, "CQ");
	md_delete(d);
}

static void md_weak_onset_check(void)
{
	struct morsedec_decoder *d = md_direct(8000, 85);
	struct md_channel *c = d->current;
	float spectrum[128];

	assert(d->bins == 128);
	d->noise = 1;
	for (uint64_t tick = 1; tick <= 56; tick++) {
		for (int i = 0; i < d->bins; i++)
			spectrum[i] = 1;
		if (tick >= 30 && (tick - 30) % 6 < 3)
			spectrum[c->bin] =
			    25; /* Three-frame dots near 38 WPM. */
		md_signal_frame(d, c, spectrum, tick, 0);
		if (tick >= 53 && tick <= 55)
			assert(!c->carrier && c->probability > .8f);
		else
			assert(c->probability < .1f);
	}
	md_delete(d);
}

static void md_live_latency_check(uint32_t rate, size_t hop, int pinned)
{
	struct morsedec_config config;
	md_config_init(&config);
	config.sample_rate = rate;
	config.hop_size = hop;
	config.max_channels = 1;
	struct morsedec_decoder *d = md_new_with_threads(&config, 1);
	assert(d && (!pinned || md_pin_frequency(d, 700)));

	uint64_t position = 0;
	size_t dot = rate / 20; /* 24 WPM */
	size_t deadline = rate / 2;
	const struct morsedec_character *chars;
	size_t count;
	md_audio_feed(d, &position, 2 * dot, 0);
	md_audio_feed(d, &position, 3 * dot, 1); /* T */
	md_audio_feed(d, &position, 3 * dot, 0);
	md_audio_feed(d, &position, dot, 1); /* E */
	md_audio_feed(d, &position, deadline - 4 * dot, 0);
	assert(md_get_characters(d, 0, &chars, &count));
	assert(count && chars[0].character == 'T');
	assert(chars[0].word_type == MORSEDEC_WORD_PROVISIONAL);
	md_audio_feed(d, &position, 4 * dot, 0);
	assert(md_get_characters(d, 0, &chars, &count));
	assert(count == 2 && chars[1].character == 'E');
	struct morsedec_channel channel;
	assert(md_get_channel(d, 0, &channel) &&
	       channel.character_count == count);
	assert(md_flush(d));
	md_text_check(d, "TE");
	assert(md_get_characters(d, 0, &chars, &count) && count == 2);
	assert(chars[0].word_type != MORSEDEC_WORD_PROVISIONAL &&
	       chars[1].word_type != MORSEDEC_WORD_PROVISIONAL);
	assert(md_reset(d) && md_get_characters(d, 0, &chars, &count) &&
	       !count);
	md_delete(d);
}

static void md_ham_qso_check(void)
{
	struct morsedec_decoder *d = md_direct(8000, 85);
	const char *text = "W7QRS DE JA1XYZ UR 5NN CPY?";
	for (size_t i = 0; text[i]; i++) {
		if (text[i] == ' ')
			continue;
		md_pattern_feed(d, md_code_find((unsigned char)text[i]), 5);
		if (text[i + 1])
			md_frames_feed(d, .001, text[i + 1] == ' ' ? 35 : 15);
	}
	md_frames_feed(d, .001, 300);
	md_text_check(d, text);
	md_delete(d);

	/* A standalone acknowledgment must acquire without a frequency hint,
	 * even when broad initial timing leaves multiple acoustic histories. */
	struct morsedec_config config;
	md_config_init(&config);
	config.max_channels = 1;
	d = md_new_with_threads(&config, 1);
	assert(d && !d->current);
	uint64_t position = 0;
	size_t dot = config.sample_rate / 20; /* 24 WPM. */
	md_audio_feed(d, &position, 3 * config.sample_rate, 0);
	md_audio_feed(d, &position, 3 * dot, 1); /* T */
	md_audio_feed(d, &position, 3 * dot, 0);
	md_audio_feed(d, &position, dot, 1); /* U */
	md_audio_feed(d, &position, dot, 0);
	md_audio_feed(d, &position, dot, 1);
	md_audio_feed(d, &position, dot, 0);
	md_audio_feed(d, &position, 3 * dot, 1);
	md_audio_feed(d, &position, 4 * config.sample_rate, 0);
	assert(d->current && d->current->stats.trained);
	md_text_check(d, "TU");
	md_delete(d);
}

static void md_public_lifecycle_check(void)
{
	struct morsedec_decoder *d = md_direct(8000, 85);
	float samples[85] = {0};
	md_allocation_guard = 1;
	for (int i = 0; i < 100; i++)
		assert(md_process(d, samples, 85));
	assert(md_flush(d) && md_flush(d) && md_reset(d));
	assert(md_pin_frequency(d, 700));
	assert(!d->current->wfst.sealed && !d->current->wfst.text_commits);
	assert(md_process(d, samples, 85) && md_flush(d));
	md_allocation_guard = 0;
	md_delete(d);
}

static void md_float_filter_check(void)
{
	struct md_filter f;
	md_filter_init(&f, 64);
	for (int i = 0; i < 4096; i++) {
		float got = md_average(&f, i % 3 ? 200.0f : 0.0001f);
		double sum = 0;
		for (int j = 0; j < f.n; j++)
			sum += f.ring[j];
		double expected = sum / f.n;
		assert(fabs(got - expected) <=
		       8 * FLT_EPSILON * fmax(1, expected));
	}
}

static void md_float_check(void)
{
	static const uint32_t values[] = {
	    0,		 0x80000000u, 1,	   0x80000001u, 0x007fffffu,
	    0x00800000u, 0x3f800000u, 0xbf800000u, 0x7f7fffffu, 0xff7fffffu,
	    0x7f800000u, 0xff800000u, 0x7fc00001u, 0xffc00001u};
	uint32_t state = 1;
	for (unsigned i = 0; i < 8192; i++) {
		uint32_t a =
		    i < sizeof(values) / sizeof(values[0]) ? values[i] : state;
		state = state * UINT32_C(1664525) + UINT32_C(1013904223);
		uint32_t b =
		    i < sizeof(values) / sizeof(values[0])
			? values[sizeof(values) / sizeof(values[0]) - i - 1]
			: state;
		float x, y;
		memcpy(&x, &a, sizeof(x));
		memcpy(&y, &b, sizeof(y));
		assert(md_finite(x) == !!isfinite(x));
		float abs_x = md_abs(x);
		assert(isnan(x) ? isnan(abs_x) : abs_x == fabsf(x));
		float lo = md_min(x, y), hi = md_max(x, y);
		float expected_lo = fminf(x, y), expected_hi = fmaxf(x, y);
		assert(isnan(expected_lo) ? isnan(lo) : lo == expected_lo);
		assert(isnan(expected_hi) ? isnan(hi) : hi == expected_hi);
	}
	assert(!signbit(md_abs(-0.0f)));
	assert(signbit(md_min(-0.0f, 0.0f)));
	assert(!signbit(md_max(-0.0f, 0.0f)));
	assert(md_clamp(1.0f, 1e-10f, 0x1.fffffep-1f) < 1.0f);
	_Static_assert(_Generic(((struct morsedec_config *)0)->min_frequency,
			   float: 1,
			   default: 0),
		       "Public config uses float");
	_Static_assert(_Generic(&md_pin_frequency,
			   int (*)(morsedec_decoder_t *, float): 1,
			   default: 0),
		       "Public input uses float");
	_Static_assert(_Generic(&md_get_snr,
			   float (*)(const morsedec_decoder_t *): 1,
			   default: 0),
		       "Public output uses float");
}

static void md_iq_feed(morsedec_decoder_t *d, double *phase, int hz,
		       size_t count, int keyed)
{
	float samples[254];
	double step = 6.283185307179586 * hz / d->geometry.sample_rate;
	while (count) {
		size_t size = count < 127 ? count : 127;
		for (size_t i = 0; i < size; i++) {
			samples[2 * i] = keyed ? .3f * cos(*phase) : 0;
			samples[2 * i + 1] = keyed ? .3f * sin(*phase) : 0;
			*phase += step;
		}
		assert(md_process_iq(d, samples, size));
		count -= size;
	}
}

static void md_iq_retune_check(void)
{
	static const char key[] = "1010100011101110111000101010000000";
	struct morsedec_config config;
	md_config_init(&config);
	config.min_frequency = -2000;
	config.max_frequency = 3400;
	morsedec_decoder_t *d = md_new_iq_with_threads(&config, 1);
	assert(d && md_pin_frequency(d, 700));
	uint64_t id = d->current->id;
	assert(md_channel_new(d, 20));
	double phase = 0;
	size_t dot = config.sample_rate * 6 / 100;
	md_iq_feed(d, &phase, 700, config.sample_rate, 0);
	for (int repeat = 0; repeat < 2; repeat++)
		for (size_t i = 0; key[i]; i++)
			md_iq_feed(d, &phase, 700, dot, key[i] == '1');
	char before[80], after[80];
	size_t required;
	assert(md_get_text(d, id, before, sizeof(before), &required) &&
	       strlen(before) >= 3);
	md_iq_feed(d, &phase, 700, dot / 2, 1);
	uint64_t frame = d->frames;
	assert(!md_retune_iq(d, NAN, -3000, 3000));
	assert(!md_retune_iq(d, -2503, 3000, -3000));
	assert(d->current->id == id && d->frames == frame);
	assert(md_retune_iq(d, -2503, -3900, 300));
	assert(d->count == 1 && d->current->id == id && d->current->pinned);
	assert(d->frames == frame && fabs(md_get_frequency(d) + 1803) < 8);
	assert(md_get_text(d, id, after, sizeof(after), &required) &&
	       !strcmp(before, after));
	md_iq_feed(d, &phase, -1803, dot - dot / 2, 1);
	for (size_t i = 1; key[i]; i++)
		md_iq_feed(d, &phase, -1803, dot, key[i] == '1');
	assert(md_flush(d));
	md_text_check(d, "SOS SOS SOS");
	md_delete(d);
}

int main(void)
{
	md_iq_retune_check();
	md_float_check();
	md_float_filter_check();
	assert(md_wfst_graph_valid());
	assert(sizeof(md_wfst_edges) / sizeof(md_wfst_edges[0]) ==
	       MD_WFST_GRAPH_EDGES);
	const size_t hops[] = {40, 85, 160};
	for (size_t h = 0; h < sizeof(hops) / sizeof(hops[0]); h++)
		for (size_t i = 0; i < sizeof(md_codes) / sizeof(md_codes[0]);
		     i++) {
			md_pattern_check(md_codes[i].pattern, md_codes[i].text,
					 hops[h], 1);
			md_pattern_check(md_codes[i].pattern, md_codes[i].text,
					 hops[h], 0);
		}
	md_pattern_check("----", "*", 85, 0);
	uint64_t frames = md_frame_count;
	md_sentence_check();
	md_acquisition_check();
	md_convergence_check();
	md_lattice_score_check();
	md_lattice_depth_check();
	md_pressure_check();
	md_duration_check();
	md_stream_check();
	md_slow_start_check();
	md_weak_onset_check();
	for (int pinned = 0; pinned <= 1; pinned++) {
		md_live_latency_check(8000, 40, pinned);
		md_live_latency_check(48000, 960, pinned);
	}
	md_ham_qso_check();
	md_public_lifecycle_check();
	md_audio_check(8000, "TEST SOS");
	md_audio_check(48000, "TEST SOS");
	md_audio_check(8000, "TEST 1234567890 1234 567 890");
	printf("WFST: %zu bytes/channel, %d nodes, max emission delay %.0f "
	       "ms, %.2f CPU us/frame\n",
	       sizeof(struct md_wfst_decoder), MD_WFST_GRAPH_NODES,
	       1000 * md_latency,
	       (double)md_decode_time / CLOCKS_PER_SEC * 1e6 / frames);
	return 0;
}
