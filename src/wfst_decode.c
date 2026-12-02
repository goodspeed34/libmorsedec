/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "internal.h"
#include <assert.h>
#include <fenv.h>
#include "wfst_graph.h"

_Static_assert(MD_WFST_GRAPH_DEGREE <= MD_WFST_DEGREE,
	       "WFST candidate capacity is too small");
_Static_assert(MD_WFST_GRAPH_NODES <= UINT8_MAX + 1,
	       "History boundary states must fit uint8_t");
_Static_assert(MD_WFST_GRAPH_EDGES <= UINT16_MAX,
	       "Candidate edge indices must fit uint16_t");
#define MD_WFST_LABEL_BITS 6
_Static_assert(MD_WFST_GRAPH_SYMBOLS <= 1 << MD_WFST_LABEL_BITS,
	       "WFST labels must fit the text identity key");

static int32_t md_wfst_duration(uint64_t frames)
{
	return frames > INT_MAX / 4 ? INT_MAX / 4 : (int32_t)frames;
}

int md_wfst_graph_valid(void)
{
	unsigned char reachable[MD_WFST_GRAPH_NODES] = {1};
	for (int pass = 0; pass < MD_WFST_GRAPH_NODES; pass++) {
		for (int i = 0; i < MD_WFST_GRAPH_NODES; i++) {
			const struct md_wfst_node *n = &md_wfst_nodes[i];
			if (!n->edge_count || n->edge_count > MD_WFST_DEGREE ||
			    n->first_edge + n->edge_count >
				MD_WFST_GRAPH_EDGES ||
			    n->output_label >= MD_WFST_GRAPH_SYMBOLS ||
			    n->duration_class > MD_WFST_NO_DURATION)
				return 0;
			for (int j = 0; j < n->edge_count; j++) {
				const struct md_wfst_edge *e =
				    &md_wfst_edges[n->first_edge + j];
				if (e->target_node >= MD_WFST_GRAPH_NODES ||
				    e->output_label >= MD_WFST_GRAPH_SYMBOLS ||
				    !md_finite(e->log_weight))
					return 0;
				int k = md_wfst_nodes[e->target_node]
					    .duration_class;
				if (e->input_label != (k < 2 ? k : 2))
					return 0;
				for (int prior = 0; prior < j; prior++)
					if (md_wfst_edges[n->first_edge + prior]
						.target_node == e->target_node)
						return 0;
				if (reachable[i])
					reachable[e->target_node] = 1;
			}
		}
	}
	for (int i = 0; i < MD_WFST_GRAPH_NODES; i++)
		if (!reachable[i])
			return 0;
	return md_wfst_symbols[0][0] == 0;
}

/* Initial speed is uncertain until STA has observed enough complete runs.
 * Broaden acquisition without relaxing the calibrated streaming model.
 */
static double md_wfst_duration_variance(const struct md_channel *c, int kind)
{
	double minimum = c->wfst.acquisition_active ? .25 : .04;
	return fmax(c->stats.variance[kind], minimum);
}

/* Log of the normal upper tail, including arguments for which erfc underflows.
 */
static double md_wfst_log_survival(double duration, double mean, double sigma)
{
	double z = (log(duration) - mean) / sigma;
	if (z < 8)
		return log(0.5 * erfc(z / sqrt(2.0)));
	double inv = 1 / (z * z);
	double series = 1 - inv + 3 * inv * inv - 15 * inv * inv * inv +
			105 * inv * inv * inv * inv;
	return -0.5 * z * z - log(z) - 0.5 * log(2 * MD_PI) + log(series);
}

static double md_wfst_survival_at(const struct morsedec_decoder *d,
				  struct md_wfst_decoder *w,
				  const struct md_channel *c, int kind,
				  unsigned int boundary)
{
	unsigned int slot = boundary & (MD_WFST_SURVIVAL_CACHE - 1);
	uint32_t key = (w->survival_cache_generation[kind] << 12) | boundary;
	if (w->survival_cache_key[kind][slot] == key)
		return w->survival_cache[kind][slot];
	double value =
	    md_wfst_log_survival((boundary + .5) * d->tick_scale,
				 c->stats.mean[kind], w->duration_sigma[kind]);
	w->survival_cache_key[kind][slot] = key;
	w->survival_cache[kind][slot] = value;
	return value;
}

void md_wfst_durations(const struct morsedec_decoder *d, struct md_channel *c)
{
	struct md_wfst_decoder *w = &c->wfst;
	int changed = 0;
	for (int k = 0; k < 5; k++) {
		double variance = md_wfst_duration_variance(c, k);
		if (w->duration_model_valid &&
		    w->duration_mean[k] == c->stats.mean[k] &&
		    w->duration_variance[k] == variance)
			continue;
		changed = 1;
		if (!++w->duration_generation[k]) {
			memset(w->duration_ready_generation[k], 0,
			       sizeof(w->duration_ready_generation[k]));
			w->duration_generation[k] = 1;
		}
		if (w->survival_cache_generation[k] == (UINT32_MAX >> 12)) {
			memset(w->survival_cache_key[k], 0,
			       sizeof(w->survival_cache_key[k]));
			w->survival_cache_generation[k] = 1;
		} else {
			w->survival_cache_generation[k]++;
		}
		w->duration_sigma[k] = sqrt(variance);
		w->survival_age[k] = UINT16_MAX;
		w->duration_mean[k] = c->stats.mean[k];
		w->duration_variance[k] = variance;
	}
	if (!changed) {
		c->stats.dirty = 0;
		return;
	}
	w->duration_model_valid = 1;
	/* An open gap needs more than an ordinary element space before the
	 * best unfinished symbol can appear in a snapshot. */
	w->preview_gap_frames =
	    2.25f * expf(c->stats.mean[MD_WFST_INTRA_DURATION]) / d->tick_scale;
	w->dash_frames =
	    expf(c->stats.mean[MD_WFST_DASH_DURATION]) / d->tick_scale;
	c->stats.dirty = 0;
}

/* Each duration transition depends only on survival at the two adjacent ages.
 * A token can retain a large age across a model update.
 */
void md_wfst_prepare_duration(const struct morsedec_decoder *d,
			      struct md_channel *c, int kind, unsigned int age)
{
	struct md_wfst_decoder *w = &c->wfst;
	assert(kind >= 0 && kind < 5 && age <= MD_WFST_AGES);
	if (!age)
		return;
	unsigned int word = age / 32;
	if (w->duration_ready_generation[kind][word] !=
	    w->duration_generation[kind]) {
		w->duration_ready_generation[kind][word] =
		    w->duration_generation[kind];
		w->duration_ready[kind][word] = 0;
	}
	uint32_t bit = UINT32_C(1) << (age % 32);
	if (w->duration_ready[kind][word] & bit)
		return;
	double previous = w->survival_age[kind] == age - 1
			      ? w->survival[kind]
			      : md_wfst_survival_at(d, w, c, kind, age - 1);
	double next = md_wfst_survival_at(d, w, c, kind, age);
	double cont = md_clamp64(next - previous, log(1e-6), log1p(-1e-6));
	w->continuation[kind][age] = (float)cont;
	w->termination[kind][age] = (float)log(-expm1(cont));
	w->survival[kind] = next;
	w->survival_age[kind] = (uint16_t)age;
	w->duration_ready[kind][word] |= bit;
}

static void md_wfst_clear_text_caches(struct md_wfst_decoder *w)
{
	/* Rerooting and recycling text slots invalidate cached pairs. */
	memset(w->timing_cache, 0, sizeof(w->timing_cache));
	if (!w->text_slot_count)
		return;
	memset(w->text_ids, 0, sizeof(w->text_ids));
	while (w->text_slot_count)
		w->text_buckets[w->text_slots[--w->text_slot_count]] = 0;
}

static void md_wfst_next_key_epoch(struct md_wfst_decoder *w)
{
	if (!++w->key_epoch) {
		memset(w->key_epochs, 0, sizeof(w->key_epochs));
		w->key_epoch = 1;
	}
}

static void md_wfst_reset_search_state(struct md_wfst_decoder *w)
{
	md_wfst_clear_text_caches(w);
	w->tokens[0][0] = (struct md_token){0};
	w->history[0] = (struct md_wfst_history){0};
	while (w->bucket_count)
		w->buckets[w->bucket_keys[--w->bucket_count]] = 0;
	w->bank = w->candidate_count = w->sealed = 0;
	w->reuse_lattice = 0;
	w->bucket_count = 0;
	w->tick = w->history_high = 0;
	w->count = 1;
	/* Discard the old pool generation. Fresh slots are initialized by
	 * intern; collection later adds reclaimed slots to the recycled free
	 * list.
	 */
	w->free_head = 0;
	w->fresh_head = 1;
	w->free_count = MD_WFST_HISTORY - 1;
}

static void md_wfst_reset_search(struct md_wfst_decoder *w)
{
	md_wfst_reset_search_state(w);
}

void md_wfst_init(const struct morsedec_decoder *d, struct md_channel *c)
{
	struct md_wfst_decoder *w = &c->wfst;
	/* Search reset clears the live beam and logically resets the history
	 * pool, hash tables and keys. New history slots are initialized lazily.
	 * Candidate/rank arrays are scratch and are overwritten before use.
	 */
	w->forced_decisions = 0;
	w->recoveries = 0;
	w->acoustic_commits = 0;
	w->text_commits = 0;
	w->history_peak = 0;
	w->acquisition_start = 0;
	w->acquisition_replays = 0;
	w->acquisition_drops = 0;
	w->acquisition_head = 0;
	w->acquisition_count = 0;
	w->acquisition_active = c->stats.learning;
	w->replaying = 0;
	w->logit_valid = 0;
	memset(w->key_epochs, 0, sizeof(w->key_epochs));
	w->key_epoch = 0;
	w->duration_model_valid = 0;
	c->decode_frame = 0;
	memset(&c->lattice, 0, sizeof(c->lattice));
	c->lattice.node_count = 1;
	for (int i = 0; i < MD_LATTICE_MAX_NODES; i++)
		c->lattice.nodes[i].first_edge = MD_LATTICE_NONE;
	for (int i = 0; i < MD_LATTICE_MAX_EDGES; i++)
		c->lattice.edges[i].next_edge = MD_LATTICE_NONE;
	memset(c->lattice_work.history_nodes, 0xff,
	       sizeof(c->lattice_work.history_nodes));
	c->lattice_work.history_nodes[0] = 0;
	c->lattice_work.path_count = 0;
	md_wfst_reset_search(w);
	w->idle_stay = d->tick_scale * log1pf(-MD_WFST_IDLE_START);
	w->idle_start = logf(-expm1f(w->idle_stay));
	float onset = MD_NEG;
	for (int i = 0; i < md_wfst_nodes[0].edge_count; i++) {
		const struct md_wfst_edge *e = &md_wfst_edges[i];
		if (e->target_node && e->log_weight > onset)
			onset = e->log_weight;
	}
	float odds =
	    expf(-MD_WFST_BEAM_WIDE + w->idle_stay - w->idle_start - onset);
	w->idle_threshold = odds / (1 + odds);
	md_wfst_durations(d, c);
}

static uint32_t md_wfst_hash(uint32_t parent, const struct md_wfst_event *e,
			     uint8_t state)
{
	uint32_t bits;
	memcpy(&bits, &e->word_probability, sizeof(bits));
	if (e->word_probability == 0)
		bits = 0;
	uint32_t acoustic_bits;
	memcpy(&acoustic_bits, &e->acoustic_score, sizeof(acoustic_bits));
	if (e->acoustic_score == 0)
		acoustic_bits = 0;
	uint64_t x =
	    e->start ^ (e->ordinal * UINT64_C(0x9e3779b97f4a7c15)) ^ bits ^
	    acoustic_bits ^ ((uint64_t)(uint32_t)e->duration << 19) ^
	    ((uint64_t)parent << 7) ^ ((uint64_t)e->output_label << 1) ^
	    ((uint64_t)e->low << 43) ^ ((uint64_t)state << 51) ^ e->domain;
	x ^= x >> 33;
	x *= UINT64_C(0xff51afd7ed558ccd);
	x ^= x >> 33;
	return (uint32_t)x & (MD_WFST_BUCKETS - 1);
}

static int md_wfst_event_equal(const struct md_wfst_event *a,
			       const struct md_wfst_event *b)
{
	return a->start == b->start && a->ordinal == b->ordinal &&
	       a->word_probability == b->word_probability &&
	       a->acoustic_score == b->acoustic_score &&
	       a->duration == b->duration &&
	       a->output_label == b->output_label && a->low == b->low &&
	       a->domain == b->domain;
}

static uint32_t md_wfst_intern(struct md_wfst_decoder *w, uint32_t parent,
			       const struct md_wfst_event *event, uint8_t state)
{
	uint32_t bucket = md_wfst_hash(parent, event, state);
	for (uint32_t i = w->buckets[bucket]; i; i = w->history[i].next)
		if (w->history[i].parent == parent &&
		    w->history[i].state == state &&
		    md_wfst_event_equal(&w->history[i].event, event))
			return i;
	/* Advance reserves two entries per survivor before any expansion. Reuse
	 * collected slots first, then initialize a fresh slot at the high-water
	 * cursor.
	 */
	assert(w->free_count);
	uint32_t id;
	if (w->free_head) {
		id = w->free_head;
		w->free_head = w->history[id].next;
	} else {
		id = w->fresh_head++;
		assert(id < MD_WFST_HISTORY);
	}
	struct md_wfst_history *h = &w->history[id];
	w->free_count--;
	if (MD_WFST_HISTORY - 1 - w->free_count > w->history_peak)
		w->history_peak = MD_WFST_HISTORY - 1 - w->free_count;
	if (id > w->history_high)
		w->history_high = id;
	h->event = *event;
	h->state = state;
	h->marked = 0;
	h->parent = parent;
	h->depth = w->history[parent].depth + 1;
	h->next = w->buckets[bucket];
	if (!w->buckets[bucket])
		w->bucket_keys[w->bucket_count++] = (uint16_t)bucket;
	w->buckets[bucket] = id;
	return id;
}

/* Rebuild indices after pruning or rerooting; never overwrite a live ancestor.
 */
static void md_wfst_collect(struct md_wfst_decoder *w, const uint32_t depth[2])
{
	int text_changed = depth[1] != 0;
	for (int i = 0; i < w->count; i++) {
		for (int domain = 0; domain < 2; domain++) {
			uint32_t p = w->tokens[w->bank][i].history[domain];
			while (p && !w->history[p].marked) {
				w->history[p].marked = 1;
				p = w->history[p].parent;
			}
		}
	}
	while (w->bucket_count)
		w->buckets[w->bucket_keys[--w->bucket_count]] = 0;
	uint32_t high = 0;
	for (uint32_t i = w->history_high; i; i--) {
		struct md_wfst_history *h = &w->history[i];
		if (!h->depth)
			continue;
		if (!h->marked) {
			text_changed |= h->event.domain == 1;
			h->depth = 0;
			h->next = w->free_head;
			w->free_head = i;
			w->free_count++;
		} else {
			if (i > high)
				high = i;
			h->marked = 0;
			h->depth -= depth[h->event.domain];
			uint32_t bucket =
			    md_wfst_hash(h->parent, &h->event, h->state);
			h->next = w->buckets[bucket];
			if (!w->buckets[bucket])
				w->bucket_keys[w->bucket_count++] =
				    (uint16_t)bucket;
			w->buckets[bucket] = i;
		}
	}
	w->history_high = high;
	if (text_changed) {
		md_wfst_clear_text_caches(w);
		w->reuse_lattice = 0;
	}
}

static uint32_t md_wfst_ancestor(const struct md_wfst_decoder *w, uint32_t a,
				 uint32_t b)
{
	while (w->history[a].depth > w->history[b].depth)
		a = w->history[a].parent;
	while (w->history[b].depth > w->history[a].depth)
		b = w->history[b].parent;
	while (a != b) {
		a = w->history[a].parent;
		b = w->history[b].parent;
	}
	return a;
}

static float md_wfst_word_probability(const struct morsedec_decoder *d,
				      const struct md_channel *c,
				      uint64_t frames);

const char *md_wfst_text(uint16_t label)
{
	return label && label < MD_WFST_GRAPH_SYMBOLS ? md_wfst_symbols[label]
						      : md_wfst_symbols[1];
}

static uint32_t md_wfst_text_key(uint16_t parent, uint16_t label)
{
	return ((uint32_t)parent << MD_WFST_LABEL_BITS) | label;
}

/* Intern label sequences independently of timing and acoustic scores.
 * A key is the exact pair (parent sequence ID, last label). The history
 * slot of the first occurrence represents the whole sequence. */
static void md_wfst_identify_text(struct md_wfst_decoder *w, uint16_t head)
{
	int count = 0;

	for (uint16_t id = head; id && !w->text_ids[id];
	     id = w->history[id].parent)
		w->trace[count++] = id;
	while (count) {
		uint16_t id = w->trace[--count];
		const struct md_wfst_history *h = &w->history[id];
		uint32_t key = md_wfst_text_key(w->text_ids[h->parent],
						h->event.output_label);
		uint32_t hash = key * UINT32_C(2654435761);
		unsigned int slot =
		    (uint32_t)(((uint64_t)hash * MD_WFST_BUCKETS) >> 32);
		while (w->text_buckets[slot] &&
		       w->text_keys[w->text_buckets[slot]] != key)
			slot = (slot + 1) & (MD_WFST_BUCKETS - 1);
		w->text_keys[id] = key;
		if (!w->text_buckets[slot]) {
			w->text_buckets[slot] = id;
			w->text_slots[w->text_slot_count++] = (uint16_t)slot;
		}
		w->text_ids[id] = w->text_buckets[slot];
	}
}

static void md_wfst_order(struct md_wfst_decoder *w, int bank, int count)
{
	for (int i = 1; i < count; i++) {
		struct md_token value = w->tokens[bank][i];
		int j = i;
		while (j && w->tokens[bank][j - 1].accumulated_score <
				value.accumulated_score) {
			w->tokens[bank][j] = w->tokens[bank][j - 1];
			j--;
		}
		w->tokens[bank][j] = value;
	}
}

static uint64_t md_wfst_boundary(const struct md_wfst_history *h)
{
	return h->event.ordinal + 1 + (uint64_t)h->event.duration;
}

/* Recombination points have identical source time, post-label WFST state and
 * depth. Sort them by time before exposing the DAG to the word Viterbi pass.
 */
static void md_wfst_lattice_prepare(const struct morsedec_decoder *d,
				    struct md_channel *c)
{
	struct md_wfst_decoder *w = &c->wfst;
	struct md_lattice *l = &c->lattice;
	struct md_lattice_work *work = &c->lattice_work;
	for (int i = 0; i < l->node_count; i++)
		work->node_order[i] = (uint16_t)i;
	for (int i = 2; i < l->node_count; i++) {
		uint16_t value = work->node_order[i];
		uint64_t time =
		    md_wfst_boundary(&w->history[work->node_history[value]]);
		int j = i;
		while (j > 1 &&
		       md_wfst_boundary(
			   &w->history
				[work->node_history[work->node_order[j - 1]]]) >
			   time) {
			work->node_order[j] = work->node_order[j - 1];
			j--;
		}
		work->node_order[j] = value;
	}
	for (int i = 0; i < l->node_count; i++) {
		uint16_t old = work->node_order[i];
		work->sorted_nodes[i] = l->nodes[old];
		w->selected[old] = (uint16_t)i;
		w->trace[i] = work->node_history[old];
	}
	memcpy(l->nodes, work->sorted_nodes,
	       l->node_count * sizeof(l->nodes[0]));
	for (int i = 0; i < l->node_count; i++)
		work->node_history[i] = w->trace[i];
	for (int i = 0; i < l->edge_count; i++) {
		uint16_t id = work->mapped_history[i];
		struct md_lattice_edge *edge = &l->edges[i];
		work->history_nodes[id] = w->selected[work->history_nodes[id]];
		edge->to_node = w->selected[edge->to_node];
		if (edge->word_space_probability < 0)
			edge->word_space_probability = md_wfst_word_probability(
			    d, c, (uint64_t)w->history[id].event.duration);
	}
}

/* Retain a DAG of complete text events. Each terminal also carries the
 * score of its unfinished suffix, so different completion times are comparable.
 * Capacity pressure is resolved by the caller before the next frame expands.
 */
static int md_wfst_lattice_build(struct md_channel *c)
{
	struct md_wfst_decoder *w = &c->wfst;
	struct md_lattice *l = &c->lattice;
	struct md_lattice_work *work = &c->lattice_work;
	w->reuse_lattice = 0;
	for (int i = 0; i < l->edge_count; i++)
		work->history_nodes[work->mapped_history[i]] = MD_LATTICE_NONE;
	work->node_history[0] = 0;
	l->node_count = 1;
	l->edge_count = l->max_depth = 0;
	l->nodes[0] = (struct md_lattice_node){.first_edge = MD_LATTICE_NONE};
	int overflow = 0;
	for (int i = 0; i < w->count; i++) {
		const struct md_token *t = &w->tokens[w->bank][i];
		int count = 0;
		uint16_t id = t->history[1];
		/* An already mapped prefix has passed the same depth and
		 * capacity checks. Walk only the unmapped suffix. */
		while (work->history_nodes[id] == MD_LATTICE_NONE &&
		       count < MD_WFST_HISTORY) {
			w->trace[count++] = id;
			id = w->history[id].parent;
		}
		uint16_t from = work->history_nodes[id];
		int complete = 1;
		float suffix = t->character_score;
		while (count) {
			uint16_t id = w->trace[count - 1];
			const struct md_wfst_event *e = &w->history[id].event;
			const char *text = md_wfst_text(e->output_label);
			int depth =
			    l->nodes[from].max_depth + (text[1] ? 2 : 1);
			if (depth > MD_LATTICE_MAX_DEPTH) {
				overflow = 1;
				break;
			}
			uint16_t to = work->history_nodes[id];
			if (to == MD_LATTICE_NONE) {
				const struct md_wfst_history *h =
				    &w->history[id];
				for (int j = 1; j < l->node_count; j++) {
					const struct md_wfst_history *other =
					    &w->history[work->node_history[j]];
					if (l->nodes[j].max_depth == depth &&
					    h->state == other->state &&
					    h->depth == other->depth &&
					    (md_wfst_nodes[h->state]
						     .node_type !=
						 MD_WFST_GAP_NODE ||
					     h->event.duration ==
						 other->event.duration) &&
					    md_wfst_boundary(h) ==
						md_wfst_boundary(other)) {
						to = (uint16_t)j;
						break;
					}
				}
				if (to == MD_LATTICE_NONE) {
					if (l->node_count ==
					    MD_LATTICE_MAX_NODES) {
						overflow = 1;
						complete = 0;
						break;
					}
					to = l->node_count++;
					work->node_history[to] = id;
					l->nodes[to] = (struct md_lattice_node){
					    .first_edge = MD_LATTICE_NONE,
					    .max_depth = (uint16_t)depth};
				}
				if (l->edge_count == MD_LATTICE_MAX_EDGES) {
					overflow = 1;
					complete = 0;
					break;
				}
				work->history_nodes[id] = to;
				uint16_t edge = l->edge_count++;
				work->mapped_history[edge] = id;
				l->edges[edge] = (struct md_lattice_edge){
				    .acoustic_score = e->acoustic_score,
				    .word_space_probability =
					e->word_probability,
				    .start_frame =
					e->start ? e->start : e->ordinal,
				    .end_frame = e->ordinal + 1,
				    .character_label = e->output_label,
				    .to_node = to,
				    .next_edge = l->nodes[from].first_edge,
				    .low_snr = e->low};
				l->nodes[from].first_edge = edge;
				l->nodes[from].edge_count++;
				if (depth > l->max_depth)
					l->max_depth = (uint16_t)depth;
			}
			from = to;
			count--;
		}
		if (!complete)
			break;
		/* A depth-limited prefix remains a valid terminal. Account for
		 * its omitted acoustic suffix without adding more lattice
		 * nodes.
		 */
		while (count)
			suffix +=
			    w->history[w->trace[--count]].event.acoustic_score;
		struct md_lattice_node *node = &l->nodes[from];
		if (!(node->flags & MD_LATTICE_NODE_FINAL) ||
		    suffix > node->final_score)
			node->final_score = suffix;
		node->flags |= MD_LATTICE_NODE_FINAL;
	}
	return overflow;
}

static void md_wfst_lattice_update(const struct morsedec_decoder *d,
				   struct md_channel *c, int force)
{
	struct md_wfst_decoder *w = &c->wfst;
	if (w->acquisition_active)
		return;
	for (int pass = 0; pass < MD_WFST_HISTORY; pass++) {
		uint32_t common = w->tokens[w->bank][0].history[1];
		for (int i = 1; i < w->count && common; i++)
			common = md_wfst_ancestor(
			    w, common, w->tokens[w->bank][i].history[1]);
		/* A subset of a previously bounded projection cannot add
		 * edges, nodes or depth. Check convergence first, since
		 * pruning alone can make a prefix common to every token. */
		if (!common && !force && w->reuse_lattice) {
			int i = 0;
			for (; i < w->count; i++) {
				uint16_t head =
				    w->tokens[w->bank][i].history[1];
				if (c->lattice_work.history_nodes[head] ==
				    MD_LATTICE_NONE)
					break;
			}
			if (i == w->count)
				return;
		}
		int overflow = md_wfst_lattice_build(c);
		if (!common && !overflow && !force) {
			w->reuse_lattice = 1;
			return;
		}
		md_wfst_lattice_prepare(d, c);
		int count = md_word_rescore(
		    d, c, common || ((overflow || force == 1) && force != 2));
		if (!count) {
			/* A real empty transcript can win at silence or EOF. */
			if (force || overflow) {
				int kept = 0;
				for (int i = 0; i < w->count; i++)
					if (!w->tokens[w->bank][i].history[1])
						w->tokens[w->bank][kept++] =
						    w->tokens[w->bank][i];
				if (kept) {
					const uint32_t depth[2] = {0, 0};
					if (overflow) {
						c->lattice.forced_commits++;
						w->forced_decisions++;
					}
					w->count = kept;
					md_wfst_collect(w, depth);
					md_wfst_lattice_build(c);
				}
			}
			return;
		}
		int commit = force ? count : 1;
		if (!force && common) {
			uint16_t target = c->lattice_work.history_nodes[common];
			for (int i = 0; i < count; i++)
				if (c->lattice.edges[c->lattice_work.path[i]]
					.to_node == target)
					commit = i + 1;
		}
		uint16_t node =
		    c->lattice.edges[c->lattice_work.path[commit - 1]].to_node;
		uint16_t prefix = c->lattice_work.node_history[node];
		uint32_t depth[2] = {0, w->history[prefix].depth};
		float prefix_score = 0;
		for (int i = 0; i < commit; i++)
			prefix_score +=
			    c->lattice.edges[c->lattice_work.path[i]]
				.acoustic_score;
		md_word_lattice_commit(d, c, commit);
		w->text_commits += (uint64_t)commit;
		if (!common && (overflow || force == 1)) {
			c->lattice.forced_commits++;
			w->forced_decisions++;
		}
		int kept = 0;
		for (int i = 0; i < w->count; i++) {
			struct md_token t = w->tokens[w->bank][i];
			uint16_t id = t.history[1];
			for (int steps = 0;
			     id && w->history[id].depth > depth[1] &&
			     steps < MD_WFST_HISTORY;
			     steps++)
				id = w->history[id].parent;
			if (!id || c->lattice_work.history_nodes[id] != node)
				continue;
			float old_prefix = 0;
			for (uint16_t p = id; p; p = w->history[p].parent)
				old_prefix +=
				    w->history[p].event.acoustic_score;
			t.accumulated_score += prefix_score - old_prefix;
			if (t.history[1] == id)
				t.history[1] = 0;
			w->tokens[w->bank][kept++] = t;
		}
		assert(kept);
		w->count = kept;
		md_wfst_order(w, w->bank, kept);
		for (uint32_t i = 1; i <= w->history_high; i++)
			if (w->history[i].event.domain == 1 &&
			    w->history[i].parent &&
			    c->lattice_work
				    .history_nodes[w->history[i].parent] ==
				node)
				w->history[i].parent = 0;
		md_wfst_collect(w, depth);
	}
}

void md_wfst_check_convergence(const struct morsedec_decoder *d,
			       struct md_channel *c)
{
	struct md_wfst_decoder *w = &c->wfst;
	if (!w->count)
		return;
	uint32_t root = w->tokens[w->bank][0].history[0];
	for (int i = 1; i < w->count && root; i++)
		root =
		    md_wfst_ancestor(w, root, w->tokens[w->bank][i].history[0]);
	if (root) {
		uint32_t depth[2] = {w->history[root].depth, 0};
		int count = 0;
		for (uint32_t id = root; id; id = w->history[id].parent)
			w->trace[count++] = (uint16_t)id;
		while (count) {
			const struct md_wfst_event *e =
			    &w->history[w->trace[--count]].event;
			if (w->replaying) {
				if (!w->acquisition_active &&
				    e->ordinal > c->stats.committed_end)
					c->stats.committed_end = e->ordinal;
				continue;
			}
			struct md_element element = {.duration = e->duration,
						     .ordinal = e->ordinal,
						     .low = e->low};
			md_stats_observe(d, c, &element);
			w->acoustic_commits++;
		}
		for (int i = 0; i < w->count; i++)
			if (w->tokens[w->bank][i].history[0] == root)
				w->tokens[w->bank][i].history[0] = 0;
		for (uint32_t i = 1; i <= w->history_high; i++)
			if (!w->history[i].event.domain &&
			    w->history[i].parent == root)
				w->history[i].parent = 0;
		md_wfst_collect(w, depth);
	}
	md_wfst_lattice_update(d, c, 0);
}

static void md_wfst_reserve(const struct morsedec_decoder *d,
			    struct md_channel *c)
{
	struct md_wfst_decoder *w = &c->wfst;
	const uint32_t depth[2] = {0};
	if (w->free_count >= 2 * MD_WFST_BEAM)
		return;
	md_wfst_collect(w, depth);
	if (w->free_count < 2 * MD_WFST_BEAM) {
		if (w->acquisition_active) {
			/* The replay ring retains the observations needed for
			 * final decoding. Release tentative text before pruning
			 * acoustic histories under pool pressure. */
			for (int i = 0; i < w->count; i++)
				w->tokens[w->bank][i].history[1] = 0;
			md_wfst_collect(w, depth);
		} else {
			md_wfst_lattice_update(d, c, 1);
		}
		if (w->free_count >= 2 * MD_WFST_BEAM)
			return;
		/* Banks are score ordered; preserve the best unfinished state.
		 */
		w->count = 1;
		w->forced_decisions++;
		md_wfst_check_convergence(d, c);
	}
	assert(w->free_count >= 2 * MD_WFST_BEAM);
}

static float md_wfst_word_probability(const struct morsedec_decoder *d,
				      const struct md_channel *c,
				      uint64_t frames)
{
	float duration = (float)frames * d->tick_scale;
	if (duration > 150)
		return 2;
	float a = md_score(&c->stats, 3, duration);
	/* Calibrate ambiguous boundaries before the word graph amplifies
	 * their odds. Long silences still force a boundary above. */
	float b = .5f * md_score(&c->stats, 4, duration);
	return b / (a + b + 1e-12f);
}

static unsigned int md_wfst_events(const struct md_token *source,
				   const struct md_wfst_edge *edge,
				   uint64_t tick, int low, struct md_token *t,
				   struct md_wfst_event event[2])
{
	unsigned int present = 0;
	int was_on = md_wfst_nodes[source->current_node_id].duration_class < 2;
	int on = edge->input_label < 2;
	/* During acquisition the provisional snapshot uses these events.
	 * Committing text still waits for calibrated replay. */
	if (edge->output_label && source->mark_tick) {
		present |= 2;
		event[1] = (struct md_wfst_event){
		    .start = source->character_start,
		    .ordinal = source->mark_tick,
		    .acoustic_score = t->character_score,
		    .duration = md_wfst_duration(tick - source->run_start),
		    .word_probability = -1,
		    .output_label = edge->output_label,
		    .low = source->character_low,
		    .domain = 1};
		t->character_low = 0;
		t->mark_tick = 0;
		t->character_start = 0;
		t->character_score = 0;
	}
	if (was_on != on) {
		if (source->run_start) {
			uint64_t length = tick - source->run_start;
			int duration = md_wfst_duration(length);
			present |= 1;
			event[0] = (struct md_wfst_event){
			    .start = source->run_start,
			    .ordinal = tick - 1,
			    .duration = was_on ? duration : -duration,
			    .low = source->run_low};
		}
		t->run_start = tick;
		t->run_low = (uint8_t)low;
	} else {
		t->run_low |= (uint8_t)low;
	}
	if (on) {
		if (!t->character_start)
			t->character_start = tick;
		t->mark_tick = tick;
	}
	if (edge->target_node)
		t->character_low |= (uint8_t)low;
	return present;
}

/* Threshold uses the local FFT-bin signal/noise power ratio at 0 dB.
 * This estimate is deliberately distinct from a 2,500 Hz benchmark SNR.
 */
static int md_wfst_narrow_marks(const struct md_channel *c, int low)
{
	return !c->wfst.acquisition_active && !low && c->mean_length &&
	       md_finite(c->square) && c->square > 2;
}

static int md_wfst_near(uint64_t a, uint64_t b, uint64_t tolerance);

static inline int md_wfst_event_near(const struct md_wfst_event *a,
				     const struct md_wfst_event *b,
				     uint64_t tolerance)
{
	return md_wfst_near(a->start, b->start, tolerance) &&
	       md_wfst_near(a->ordinal, b->ordinal, tolerance) &&
	       md_wfst_near((uint64_t)a->duration, (uint64_t)b->duration,
			    tolerance);
}

static int md_wfst_same_history(const struct md_wfst_decoder *w, uint16_t ha,
				uint16_t hb, uint64_t tolerance)
{
	for (int i = 0; i < MD_WFST_HISTORY; i++) {
		if (ha == hb)
			return 1;
		if (!ha || !hb)
			return 0;
		if (!md_wfst_event_near(&w->history[ha].event,
					&w->history[hb].event, tolerance))
			return 0;
		ha = w->history[ha].parent;
		hb = w->history[hb].parent;
	}
	return 0;
}

static int md_wfst_same_timing(struct md_wfst_decoder *w,
			       const struct md_token *a,
			       const struct md_token *b, uint64_t tolerance)
{
	if (!md_wfst_near(a->character_start, b->character_start, tolerance) ||
	    !md_wfst_near(a->mark_tick, b->mark_tick, tolerance))
		return 0;
	uint16_t ha = a->history[1], hb = b->history[1];
	if (ha == hb || !ha || !hb)
		return ha == hb;
	/* Most comparisons end at the first event. Cache only the remaining
	 * immutable suffix, which can recur across tokens and frames. */
	if (!md_wfst_event_near(&w->history[ha].event, &w->history[hb].event,
				tolerance))
		return 0;
	ha = w->history[ha].parent;
	hb = w->history[hb].parent;
	if (ha == hb || !ha || !hb)
		return ha == hb;

	/* The merge tolerance is one nominal tick at 5–20 ms hops, so
	 * its rounded frame count fits in two bits. */
	uint32_t pair =
	    ha < hb ? ha * MD_WFST_HISTORY + hb : hb * MD_WFST_HISTORY + ha;
	uint32_t key = 4u * pair + (uint32_t)tolerance;
	uint32_t hash = key * UINT32_C(2654435761);
	uint32_t slot = ((uint64_t)hash * MD_WFST_TIMING_CACHE) >> 32;
	uint32_t entry = w->timing_cache[slot];
	if (entry >> 1 == key)
		return entry & 1;
	int same = md_wfst_same_history(w, ha, hb, tolerance);
	w->timing_cache[slot] = (key << 1) | same;
	return same;
}

static void md_wfst_candidate_add(struct md_wfst_decoder *w,
				  const struct md_wfst_candidate *candidate,
				  uint64_t tolerance)
{
	const struct md_token *source = &w->tokens[w->bank][candidate->source];
	/* Adjacent state IDs and ages often arrive together. Multiply before
	 * selecting the high bits so these keys do not form probe clusters. */
	uint32_t key = ((candidate->current_node_id * (MD_WFST_AGES + 1u) +
			 candidate->frame_age) ^
			candidate->text_key) *
		       UINT32_C(2654435761);
	key = (uint32_t)(((uint64_t)key * MD_WFST_KEYS) >> 32);
	for (int probe = 0;
	     probe < MD_WFST_KEYS && w->key_epochs[key] == w->key_epoch;
	     probe++) {
		struct md_wfst_candidate *old =
		    &w->candidates[w->keys[key] - 1];
		const struct md_token *other = &w->tokens[w->bank][old->source];
		if (old->current_node_id == candidate->current_node_id &&
		    old->frame_age == candidate->frame_age &&
		    (w->acquisition_active ||
		     (old->text_key == candidate->text_key &&
		      md_wfst_same_timing(w, other, source, tolerance)))) {
			if (candidate->accumulated_score >
			    old->accumulated_score)
				*old = *candidate;
			return;
		}
		key = (key + 1) & (MD_WFST_KEYS - 1);
	}
	assert(w->key_epochs[key] != w->key_epoch &&
	       w->candidate_count < MD_WFST_CANDIDATES);
	w->key_epochs[key] = w->key_epoch;
	w->keys[key] = (uint16_t)(w->candidate_count + 1);
	w->candidates[w->candidate_count++] = *candidate;
}

static int md_wfst_near(uint64_t a, uint64_t b, uint64_t tolerance)
{
	uint64_t difference = a - b;
	return (difference <= tolerance) |
	       (tolerance && difference >= UINT64_C(0) - tolerance);
}

/* Stable insertion ranks short lists that fit in the beam and need no
 * diversity reordering. Equal scores retain expansion order. */
static int md_wfst_rank_direct(struct md_channel *c, float best, int narrow)
{
	struct md_wfst_decoder *w = &c->wfst;
	float_t normal = best - (w->acquisition_active ? MD_WFST_BEAM_NORMAL
						       : MD_WFST_BEAM_WIDE);
	float_t clear = best - MD_WFST_BEAM_CLEAR;
	int count = 0;

	for (int i = 0; i < w->candidate_count; i++) {
		const struct md_wfst_candidate *candidate = &w->candidates[i];
		float_t limit =
		    narrow && md_wfst_nodes[candidate->current_node_id]
				      .node_type == MD_WFST_MARK_NODE
			? clear
			: normal;
		float score = candidate->accumulated_score;
		if (!(score > MD_NEG) || score < limit)
			continue;
		int pos = count;
		while (pos > 0 &&
		       w->candidates[w->selected[pos - 1]].accumulated_score <
			   score) {
			w->selected[pos] = w->selected[pos - 1];
			pos--;
		}
		w->selected[pos] = (uint16_t)i;
		count++;
	}
	return count;
}

static int md_wfst_rank_better(const float *rank_values, uint16_t a, uint16_t b)
{
	return rank_values[a] > rank_values[b] ||
	       (rank_values[a] == rank_values[b] && a < b);
}

static int md_wfst_rank_worse(const float *rank_values, uint16_t a, uint16_t b)
{
	return md_wfst_rank_better(rank_values, b, a);
}

/* Extract the stable top beam without rescanning every candidate per pick. */
static int md_wfst_rank_top(struct md_wfst_decoder *w)
{
	int count = 0;
	for (int i = 0; i < w->candidate_count; i++) {
		if (w->rank_values[i] <= MD_NEG)
			continue;
		uint16_t candidate = (uint16_t)i;
		if (count < MD_WFST_BEAM) {
			int pos = count++;
			while (pos) {
				int parent = (pos - 1) / 2;
				if (!md_wfst_rank_worse(w->rank_values,
							candidate,
							w->selected[parent]))
					break;
				w->selected[pos] = w->selected[parent];
				pos = parent;
			}
			w->selected[pos] = candidate;
		} else if (md_wfst_rank_better(w->rank_values, candidate,
					       w->selected[0])) {
			w->selected[0] = candidate;
			int pos = 0;
			for (;;) {
				int child = 2 * pos + 1;
				if (child >= count)
					break;
				if (child + 1 < count &&
				    md_wfst_rank_worse(w->rank_values,
						       w->selected[child + 1],
						       w->selected[child]))
					child++;
				if (!md_wfst_rank_worse(w->rank_values,
							w->selected[child],
							w->selected[pos]))
					break;
				uint16_t swap = w->selected[pos];
				w->selected[pos] = w->selected[child];
				w->selected[child] = swap;
				pos = child;
			}
		}
	}
	for (int end = count - 1; end > 0; end--) {
		uint16_t swap = w->selected[0];
		w->selected[0] = w->selected[end];
		w->selected[end] = swap;
		int pos = 0;
		for (;;) {
			int child = 2 * pos + 1;
			if (child >= end)
				break;
			if (child + 1 < end &&
			    md_wfst_rank_worse(w->rank_values,
					       w->selected[child + 1],
					       w->selected[child]))
				child++;
			if (!md_wfst_rank_worse(w->rank_values,
						w->selected[child],
						w->selected[pos]))
				break;
			swap = w->selected[pos];
			w->selected[pos] = w->selected[child];
			w->selected[child] = swap;
			pos = child;
		}
	}
	return count;
}

static int md_wfst_group_better(const float *group_best,
				const uint16_t *group_best_index, uint16_t a,
				uint16_t b)
{
	return group_best[a] > group_best[b] ||
	       (group_best[a] == group_best[b] &&
		group_best_index[a] < group_best_index[b]);
}

static void md_wfst_group_heap_down(uint16_t *heap, int count, int pos,
				    const float *group_best,
				    const uint16_t *group_best_index)
{
	for (;;) {
		int child = 2 * pos + 1;
		if (child >= count)
			break;
		if (child + 1 < count &&
		    md_wfst_group_better(group_best, group_best_index,
					 heap[child + 1], heap[child]))
			child++;
		if (!md_wfst_group_better(group_best, group_best_index,
					  heap[child], heap[pos]))
			break;
		uint16_t swap = heap[pos];
		heap[pos] = heap[child];
		heap[child] = swap;
		pos = child;
	}
}

/* Greedy rank pruning preserves the raw acoustic score. Only selection scores
 * pay a diversity cost for nearby duration variants of the same label history.
 */
static int md_wfst_rank(const struct morsedec_decoder *d, struct md_channel *c,
			float best, int narrow)
{
	struct md_wfst_decoder *w = &c->wfst;
	uint64_t tolerance = (uint64_t)md_frames(d, 2);
	int head[MD_WFST_CANDIDATES], next[MD_WFST_CANDIDATES];
	uint16_t group_heap[MD_WFST_CANDIDATES];
	uint16_t groups[MD_WFST_CANDIDATES];
	uint16_t group_map[MD_WFST_KEYS] = {0};
	uint16_t group_best_index[MD_WFST_CANDIDATES];
	float group_best[MD_WFST_CANDIDATES];
	int diversity = !w->acquisition_active && w->count > 1;
	int group_count = 0, heap_count = 0;
	float_t normal = best - (w->acquisition_active ? MD_WFST_BEAM_NORMAL
						       : MD_WFST_BEAM_WIDE);
	float_t clear = best - MD_WFST_BEAM_CLEAR;
	/* Beam eligibility is invariant during selection. Keep a contiguous
	 * score bank and update it alongside every diversity penalty.
	 */
	for (int i = 0; i < w->candidate_count; i++) {
		const struct md_wfst_candidate *t = &w->candidates[i];
		float_t limit =
		    narrow && md_wfst_nodes[t->current_node_id].node_type ==
				  MD_WFST_MARK_NODE
			? clear
			: normal;
		w->rank_values[i] = t->accumulated_score < limit
					? MD_NEG
					: t->accumulated_score;
		if (diversity) {
			uint32_t hash =
			    (t->text_key ^ (t->current_node_id * 2053u)) *
			    UINT32_C(2654435761);
			unsigned int hash_slot =
			    (unsigned int)(((uint64_t)hash * MD_WFST_KEYS) >>
					   32);
			uint16_t group = group_map[hash_slot];
			if (!group) {
				group = (uint16_t)(++group_count);
				group_map[hash_slot] = group;
				head[group - 1] = -1;
				group_best[group - 1] = MD_NEG;
				group_best_index[group - 1] = UINT16_MAX;
			}
			groups[i] = group - 1;
			if (w->rank_values[i] > MD_NEG &&
			    (w->rank_values[i] > group_best[group - 1] ||
			     (w->rank_values[i] == group_best[group - 1] &&
			      i < group_best_index[group - 1]))) {
				group_best[group - 1] = w->rank_values[i];
				group_best_index[group - 1] = (uint16_t)i;
			}
		}
	}
	/* If diversity cannot change membership, extract the stable top beam
	 * directly. This covers acquisition and frames with no shared groups.
	 */
	if (!diversity || group_count == w->candidate_count)
		return md_wfst_rank_top(w);
	/* Keep eligible candidates in original order within each bucket.
	 * Diversity compares destination and text to handle hash collisions. */
	for (int i = w->candidate_count - 1; i >= 0; i--) {
		if (w->rank_values[i] <= MD_NEG)
			continue;
		next[i] = head[groups[i]];
		head[groups[i]] = i;
	}
	for (int group = 0; group < group_count; group++)
		if (group_best_index[group] != UINT16_MAX)
			group_heap[heap_count++] = (uint16_t)group;
	for (int pos = heap_count / 2 - 1; pos >= 0; pos--)
		md_wfst_group_heap_down(group_heap, heap_count, pos, group_best,
					group_best_index);
	int count = 0;
	for (; count < MD_WFST_BEAM; count++) {
		if (!heap_count)
			break;
		uint16_t group = group_heap[0];
		int chosen = group_best_index[group];
		w->selected[count] = (uint16_t)chosen;
		if (head[group] == chosen && next[chosen] < 0) {
			group_heap[0] = group_heap[--heap_count];
			md_wfst_group_heap_down(group_heap, heap_count, 0,
						group_best, group_best_index);
			continue;
		}
		const struct md_wfst_candidate *picked = &w->candidates[chosen];
		const struct md_token *source =
		    &w->tokens[w->bank][picked->source];
		uint64_t age_low = picked->frame_age > tolerance
				       ? picked->frame_age - tolerance
				       : 0;
		uint64_t age_high = picked->frame_age + tolerance;
		uint64_t start_low = source->character_start > tolerance
					 ? source->character_start - tolerance
					 : 0;
		uint64_t start_high =
		    source->character_start > UINT64_MAX - tolerance
			? UINT64_MAX
			: source->character_start + tolerance;
		uint64_t mark_low = source->mark_tick > tolerance
					? source->mark_tick - tolerance
					: 0;
		uint64_t mark_high = source->mark_tick > UINT64_MAX - tolerance
					 ? UINT64_MAX
					 : source->mark_tick + tolerance;
		group_best[group] = MD_NEG;
		group_best_index[group] = UINT16_MAX;
		for (int *link = &head[group]; *link >= 0;) {
			int i = *link;
			if (i == chosen) {
				*link = next[i];
				continue;
			}
			link = &next[i];
			const struct md_wfst_candidate *other =
			    &w->candidates[i];
			if (w->rank_values[i] > MD_NEG / 2 &&
			    other->current_node_id == picked->current_node_id &&
			    other->text_key == picked->text_key &&
			    other->frame_age >= age_low &&
			    other->frame_age <= age_high) {
				const struct md_token *t =
				    &w->tokens[w->bank][other->source];
				if (t->character_start >= start_low &&
				    t->character_start <= start_high &&
				    t->mark_tick >= mark_low &&
				    t->mark_tick <= mark_high)
					w->rank_values[i] -=
					    MD_WFST_DIVERSITY_COST;
			}
			if (w->rank_values[i] > MD_NEG &&
			    (w->rank_values[i] > group_best[group] ||
			     (w->rank_values[i] == group_best[group] &&
			      i < group_best_index[group]))) {
				group_best[group] = w->rank_values[i];
				group_best_index[group] = (uint16_t)i;
			}
		}
		/* A group's priority can only decrease after selection. */
		if (group_best_index[group] == UINT16_MAX)
			group_heap[0] = group_heap[--heap_count];
		md_wfst_group_heap_down(group_heap, heap_count, 0, group_best,
					group_best_index);
	}
	return count;
}

/* A long observed silence closes pending characters without requiring every
 * low-scoring duration tail to enter idle. Keep the physical gap state and age;
 * its future continuation costs belong to the next character's score.
 */
static void md_wfst_close_gap(const struct morsedec_decoder *d,
			      struct md_channel *c)
{
	struct md_wfst_decoder *w = &c->wfst;
	md_wfst_reserve(d, c);
	for (int i = 0; i < w->count; i++) {
		struct md_token *t = &w->tokens[w->bank][i];
		const struct md_wfst_node *node =
		    &md_wfst_nodes[t->current_node_id];
		if (!t->mark_tick || node->node_type == MD_WFST_MARK_NODE)
			continue;
		struct md_wfst_event event = {
		    .start = t->character_start,
		    .ordinal = t->mark_tick,
		    .duration = md_wfst_duration(w->tick - t->mark_tick),
		    .word_probability = 2,
		    .acoustic_score = t->character_score,
		    .output_label = node->output_label ? node->output_label : 1,
		    .low = t->character_low,
		    .domain = 1};
		t->history[1] = md_wfst_intern(w, t->history[1], &event,
					       (uint8_t)t->current_node_id);
		if (t->mark_tick > c->decode_frame)
			c->decode_frame = t->mark_tick;
		t->character_start = t->mark_tick = 0;
		t->character_low = 0;
		t->character_score = 0;
	}
	md_wfst_lattice_update(d, c, 2);
	md_word_emit(d, c, 1);
}

static void md_wfst_idle_step(const struct morsedec_decoder *d,
			      struct md_channel *c, uint64_t current_tick,
			      int low_snr)
{
	struct md_wfst_decoder *w = &c->wfst;
	struct md_token *idle = &w->tokens[w->bank][0];
	idle->run_low |= (uint8_t)!!low_snr;
	if (idle->run_start &&
	    current_tick - idle->run_start >= (uint64_t)md_frames(d, 150))
		md_word_emit(d, c, 1);
}

static void md_wfst_step(const struct morsedec_decoder *d, struct md_channel *c,
			 float p_key, uint64_t current_tick, int low_snr)
{
	struct md_wfst_decoder *w = &c->wfst;
	if (w->sealed || current_tick <= w->tick)
		return;
	p_key =
	    md_finite(p_key) ? md_clamp(p_key, 1e-10f, 0x1.fffffep-1f) : .5f;
	int narrow = md_wfst_narrow_marks(c, low_snr);
	struct md_token *idle = &w->tokens[w->bank][0];
	if (w->count == 1 && !idle->current_node_id && !idle->history[0] &&
	    (w->acquisition_active || !idle->history[1]) &&
	    p_key < w->idle_threshold && !c->stats.dirty &&
	    w->free_count >= 2 * MD_WFST_BEAM) {
		w->tick = current_tick;
		md_wfst_idle_step(d, c, current_tick, low_snr);
		return;
	}
	md_wfst_reserve(d, c);
	if (c->stats.dirty)
		md_wfst_durations(d, c);
	w->tick = current_tick;
	idle = &w->tokens[w->bank][0];
	/* Exact idle shortcut: both onset edges would be outside the beam.
	 * The previous convergence pass has committed eligible histories.
	 */
	if (w->count == 1 && !idle->current_node_id && !idle->history[0] &&
	    (w->acquisition_active || !idle->history[1]) &&
	    p_key < w->idle_threshold) {
		md_wfst_idle_step(d, c, current_tick, low_snr);
		return;
	}
	/* The common gap log likelihood cancels during normalization. */
	float logit;
	/* Reuse an exact logit only after confirming its input and rounding
	 * mode. */
	if (w->logit_valid && p_key == w->logit_probability) {
		int rounding = fegetround();
		if (w->logit_rounding_valid && rounding == w->logit_rounding) {
			logit = w->logit_value;
		} else {
			logit = logf(p_key / (1 - p_key));
			w->logit_value = logit;
			w->logit_rounding = rounding;
			w->logit_rounding_valid = 1;
		}
	} else {
		logit = logf(p_key / (1 - p_key));
		w->logit_probability = p_key;
		w->logit_value = logit;
		w->logit_rounding_valid = 0;
		w->logit_valid = 1;
	}
	float observation[2] = {logit, 0};
	/* Before the expected end of a calibrated dash, allow a frame of
	 * interference without letting its negative evidence alone prune
	 * the continuing mark. Onsets and dots retain the full likelihood.
	 */
	float dash_frames = w->dash_frames;
	md_wfst_next_key_epoch(w);
	w->candidate_count = 0;
	uint64_t merge_tolerance = (uint64_t)md_frames(d, 1);
	int single = w->count == 1;
	float best = MD_NEG;
	for (int i = 0; i < w->count; i++) {
		const struct md_token *t = &w->tokens[w->bank][i];
		const struct md_wfst_node *n =
		    &md_wfst_nodes[t->current_node_id];
		int kind = n->duration_class;
		float continuation = w->idle_stay, termination = w->idle_start;
		if (kind != MD_WFST_NO_DURATION) {
			md_wfst_prepare_duration(d, c, kind, t->frame_age);
			continuation = w->continuation[kind][t->frame_age];
			termination = w->termination[kind][t->frame_age];
		}
		float_t leave_score = t->accumulated_score + termination;
		float_t stay_score = t->accumulated_score + continuation;
		int clip_dash = !w->acquisition_active &&
				kind == MD_WFST_DASH_DURATION &&
				t->frame_age < dash_frames;
		uint16_t head = w->acquisition_active ? 0 : t->history[1];
		if (!single && head && !w->text_ids[head])
			md_wfst_identify_text(w, head);
		for (int j = 0; j < n->edge_count; j++) {
			const struct md_wfst_edge *e =
			    &md_wfst_edges[n->first_edge + j];
			int stay = e->target_node == t->current_node_id;
			float acoustic =
			    observation[e->input_label == MD_WFST_GAP];
			if (stay && clip_dash)
				acoustic = md_max(acoustic, -4.0f);
			float score = (stay ? stay_score : leave_score) +
				      e->log_weight + acoustic;
			float cutoff =
			    narrow && md_wfst_nodes[e->target_node].node_type ==
					  MD_WFST_MARK_NODE
				? MD_WFST_BEAM_CLEAR
				: MD_WFST_BEAM_WIDE;
			if (!md_finite(score) || score < best - cutoff)
				continue;
			if (score > best)
				best = score;
			struct md_wfst_candidate candidate;
			candidate.source = (uint8_t)i;
			candidate.edge = n->first_edge + j;
			candidate.current_node_id = (uint8_t)e->target_node;
			candidate.frame_age =
			    !e->target_node ? 0
			    : stay
				? (t->frame_age + (t->frame_age < MD_WFST_AGES))
				: 1;
			candidate.accumulated_score = score;
			/* One token's outgoing edges have distinct
			 * destinations. */
			if (single) {
				candidate.text_key = 0;
				w->candidates[w->candidate_count++] = candidate;
				continue;
			}
			candidate.text_key = w->text_keys[head];
			if (e->output_label && t->mark_tick &&
			    !w->acquisition_active)
				candidate.text_key = md_wfst_text_key(
				    w->text_ids[head], e->output_label);
			md_wfst_candidate_add(w, &candidate, merge_tolerance);
		}
	}
	/* With at most two candidates, any diversity penalty would only
	 * change the score of the last pick. Acquisition skips it altogether.
	 */
	int direct = single || w->candidate_count <= 2 ||
		     (w->acquisition_active && w->candidate_count <= 8);
	int count = direct ? md_wfst_rank_direct(c, best, narrow)
			   : md_wfst_rank(d, c, best, narrow);
	for (int i = 0; i < count; i++) {
		struct md_wfst_candidate *candidate =
		    &w->candidates[w->selected[i]];
		struct md_token *t = &w->tokens[!w->bank][i];
		*t = w->tokens[w->bank][candidate->source];
		t->current_node_id = candidate->current_node_id;
		t->frame_age = candidate->frame_age;
		t->character_score +=
		    candidate->accumulated_score - t->accumulated_score;
		t->accumulated_score = candidate->accumulated_score - best;
		struct md_wfst_event event[2] = {0};
		unsigned int present =
		    md_wfst_events(&w->tokens[w->bank][candidate->source],
				   &md_wfst_edges[candidate->edge],
				   current_tick, !!low_snr, t, event);
		if (!w->acquisition_active && (present & 2) &&
		    event[1].ordinal > c->decode_frame)
			c->decode_frame = event[1].ordinal;
		for (int domain = 0; domain < 2; domain++)
			if (present & (1u << domain))
				t->history[domain] = md_wfst_intern(
				    w, t->history[domain], &event[domain],
				    domain ? (uint8_t)t->current_node_id : 0);
	}
	/* Diversity affects membership, but recovery needs acoustic ordering.
	 * Rank already emits that order when diversity is disabled.
	 */
	if (!direct && !w->acquisition_active)
		md_wfst_order(w, !w->bank, count);
	w->bank = !w->bank;
	w->count = count;
	if (!count) {
		w->recoveries++;
		w->count = 1;
		w->tokens[w->bank][0] = (struct md_token){0};
	}
	md_wfst_check_convergence(d, c);
	const struct md_token *best_token = &w->tokens[w->bank][0];
	if (!w->acquisition_active && p_key < .1f && best_token->run_start &&
	    md_wfst_nodes[best_token->current_node_id].node_type !=
		MD_WFST_MARK_NODE &&
	    current_tick - best_token->run_start >= (uint64_t)md_frames(d, 150))
		md_wfst_close_gap(d, c);
}

/* Replay only bounded soft observations, never DSP or STA updates. Initial
 * priors must not irreversibly label the first characters before calibration.
 */
static void md_wfst_replay(const struct morsedec_decoder *d,
			   struct md_channel *c, int acquiring)
{
	struct md_wfst_decoder *w = &c->wfst;
	w->acquisition_active = acquiring;
	w->replaying = 1;
	w->acquisition_replays++;
	md_wfst_reset_search(w);
	/* Acquisition and calibrated replay use different predictive widths. */
	md_wfst_durations(d, c);
	for (unsigned int i = 0; i < w->acquisition_count; i++) {
		unsigned int index =
		    (w->acquisition_head + i) % MD_WFST_ACQUISITION;
		md_wfst_step(d, c, w->acquisition_probability[index],
			     w->acquisition_start + i,
			     w->acquisition_low[index]);
	}
	w->replaying = 0;
	if (!acquiring)
		w->acquisition_count = w->acquisition_head = 0;
}

void md_wfst_advance(const struct morsedec_decoder *d, struct md_channel *c,
		     float p_key, uint64_t current_tick, int low_snr)
{
	struct md_wfst_decoder *w = &c->wfst;
	if (w->sealed || current_tick <= w->tick)
		return;
	if (w->acquisition_active && !c->stats.learning)
		md_wfst_replay(d, c, 0);
	if (w->acquisition_active) {
		if (w->acquisition_count &&
		    current_tick != w->acquisition_start + w->acquisition_count)
			w->acquisition_count = w->acquisition_head = 0;
		if (!w->acquisition_count)
			w->acquisition_start = current_tick;
		if (w->acquisition_count == MD_WFST_ACQUISITION) {
			w->acquisition_head =
			    (w->acquisition_head + 1) % MD_WFST_ACQUISITION;
			w->acquisition_start++;
			w->acquisition_drops++;
			w->acquisition_count--;
		}
		unsigned int index =
		    (w->acquisition_head + w->acquisition_count++) %
		    MD_WFST_ACQUISITION;
		w->acquisition_probability[index] = p_key;
		w->acquisition_low[index] = !!low_snr;
	}
	md_wfst_step(d, c, p_key, current_tick, low_snr);
	if (w->acquisition_active && c->quiet == md_frames(d, 75)) {
		/* A short QSO may end before acoustic histories agree. Four
		 * marks on the best path permit calibration at a real pause;
		 * fewer marks still require normal convergence or pinning. */
		int marks = c->stats.acquisition_marks;
		uint32_t id = w->tokens[w->bank][0].history[0];
		while (id && marks < 4) {
			marks += w->history[id].event.duration > 0;
			id = w->history[id].parent;
		}
		if (marks >= 4) {
			w->count = 1;
			md_wfst_check_convergence(d, c);
			md_stats_release(d, c);
		}
	}
	if (w->acquisition_active && !c->stats.learning)
		md_wfst_replay(d, c, 0);
	else if (w->acquisition_active && c->stats.acquisition_seeded &&
		 !w->acquisition_replays)
		md_wfst_replay(d, c, 1);
}

static void md_wfst_preview_event(const struct morsedec_decoder *d,
				  struct md_channel *c,
				  const struct md_wfst_event *event)
{
	const char *text = md_wfst_text(event->output_label);
	float probability = event->word_probability;
	if (probability < 0)
		probability = md_wfst_word_probability(d, c, event->duration);
	struct morsedec_character chars[2] = {0};
	size_t count = text[1] ? 2 : 1;
	for (size_t i = 0; i < count; i++) {
		chars[i].character = (unsigned char)text[i];
		chars[i].word_type = MORSEDEC_WORD_PROVISIONAL;
		chars[i].ordinal = (event->ordinal - 1) * 256 + i;
		chars[i].low_snr = event->low;
		chars[i].word_space_probability =
		    i + 1 == count ? probability : .001f;
		chars[i].word_end = i + 1 == count && probability > .5f;
	}
	md_message_merge(&c->preview, chars, count);
}

void md_wfst_preview(const struct morsedec_decoder *d, struct md_channel *c)
{
	struct md_wfst_decoder *w = &c->wfst;
	const struct md_token *best = &w->tokens[w->bank][0];
	const struct md_wfst_node *node = &md_wfst_nodes[best->current_node_id];
	uint64_t gap = best->mark_tick ? w->tick - best->mark_tick : 0;
	int pending = best->mark_tick && node->node_type == MD_WFST_GAP_NODE &&
		      node->output_label > 1 && c->probability < .1f &&
		      gap >= w->preview_gap_frames;
	uint64_t committed =
	    c->message.count
		? c->message.chars[c->message.count - 1].ordinal / 256 + 1
		: 0;
	size_t count = 0;
	for (uint16_t id = best->history[1];
	     id && count < MORSEDEC_MESSAGE_CAPACITY &&
	     w->history[id].event.ordinal > committed;
	     id = w->history[id].parent)
		w->trace[count++] = id;
	c->preview.count = 0;
	if (!count && (!pending || best->mark_tick <= committed))
		return;

	memcpy(c->preview.chars, c->message.chars,
	       c->message.count * sizeof(c->message.chars[0]));
	c->preview.count = c->message.count;
	while (count)
		md_wfst_preview_event(d, c,
				      &w->history[w->trace[--count]].event);
	if (pending && best->mark_tick > committed) {
		struct md_wfst_event event = {
		    .ordinal = best->mark_tick,
		    .duration = md_wfst_duration(gap),
		    .word_probability = -1,
		    .output_label = node->output_label,
		    .low = best->character_low,
		};
		md_wfst_preview_event(d, c, &event);
	}
}

void md_wfst_flush(const struct morsedec_decoder *d, struct md_channel *c)
{
	struct md_wfst_decoder *w = &c->wfst;
	if (w->sealed)
		return;
	c->preview.count = 0;
	md_stats_release(d, c);
	if (w->acquisition_active)
		md_wfst_replay(d, c, 0);
	md_wfst_reserve(d, c);
	if (c->stats.dirty)
		md_wfst_durations(d, c);
	/* Finalize every surviving head before the word layer chooses a path.
	 */
	for (int i = 0; i < w->count; i++) {
		struct md_token *t = &w->tokens[w->bank][i];
		int k = md_wfst_nodes[t->current_node_id].duration_class;
		if (k != MD_WFST_NO_DURATION) {
			md_wfst_prepare_duration(d, c, k, t->frame_age);
			t->character_score += w->termination[k][t->frame_age];
		}
		if (t->run_start && w->tick >= t->run_start) {
			int duration =
			    md_wfst_duration(w->tick - t->run_start + 1);
			struct md_wfst_event event = {
			    .start = t->run_start,
			    .ordinal = w->tick,
			    .duration = k < 2 ? duration : -duration,
			    .low = t->run_low};
			t->history[0] =
			    md_wfst_intern(w, t->history[0], &event, 0);
		}
		if (t->mark_tick) {
			uint16_t label =
			    md_wfst_nodes[t->current_node_id].output_label;
			struct md_wfst_event event = {
			    .start = t->character_start,
			    .ordinal = t->mark_tick,
			    .duration =
				md_wfst_duration(w->tick - t->mark_tick),
			    .word_probability = 2,
			    .acoustic_score = t->character_score,
			    .output_label = label ? label : 1,
			    .low = t->character_low,
			    .domain = 1};
			t->history[1] =
			    md_wfst_intern(w, t->history[1], &event, 0);
			t->character_score = 0;
		}
	}
	md_wfst_check_convergence(d, c);
	md_wfst_lattice_update(d, c, 2);
	md_wfst_check_convergence(d, c);
	md_stats_release(d, c);
	md_word_emit(d, c, 1);
	w->sealed = 1;
}
