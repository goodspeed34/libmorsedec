/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef MD_WFST_DECODE_H
#define MD_WFST_DECODE_H

#include <stdint.h>

#define MD_WFST_BEAM 100
#define MD_WFST_BEAM_CLEAR 8.0f
#define MD_WFST_BEAM_NORMAL 8.0f
#define MD_WFST_BEAM_WIDE 10.0f
#define MD_WFST_DIVERSITY_COST 2.0f
#ifndef MD_WFST_IDLE_START
#define MD_WFST_IDLE_START .05f
#endif
#define MD_WFST_ACQUISITION 4096
#define MD_WFST_HISTORY 4096
#define MD_WFST_BUCKETS 8192
#define MD_WFST_AGES 2048
#define MD_WFST_SURVIVAL_CACHE 64
#define MD_WFST_TIMING_CACHE 256
#define MD_WFST_DEGREE 4
#define MD_WFST_CANDIDATES (MD_WFST_BEAM * MD_WFST_DEGREE)
#define MD_WFST_KEYS 1024

enum md_wfst_input_label {
	MD_WFST_DOT,
	MD_WFST_DASH,
	MD_WFST_GAP,
};
enum md_wfst_node_type {
	MD_WFST_IDLE_NODE,
	MD_WFST_MARK_NODE,
	MD_WFST_GAP_NODE,
};
enum md_wfst_duration_class {
	MD_WFST_DOT_DURATION,
	MD_WFST_DASH_DURATION,
	MD_WFST_INTRA_DURATION,
	MD_WFST_CHARACTER_DURATION,
	MD_WFST_WORD_DURATION,
	MD_WFST_NO_DURATION,
};

/* Labels describe the destination observation; duration classes are in nodes.
 */
struct md_wfst_edge {
	uint16_t target_node;
	uint8_t input_label;
	uint16_t output_label;
	float log_weight;
};
struct md_wfst_node {
	uint16_t first_edge, edge_count, output_label;
	uint8_t node_type, duration_class;
};
struct md_token {
	float accumulated_score, character_score;
	uint64_t run_start, mark_tick, character_start;
	uint16_t history[2], frame_age, current_node_id;
	uint8_t run_low, character_low;
};
/* Pool indices belong to one channel; zero denotes the committed root.
 * Events stay immutable until convergence or collection reclaims their slots.
 * Domain 0 records physical intervals; domain 1 records text events. */
struct md_wfst_event {
	uint64_t start, ordinal;
	float word_probability, acoustic_score;
	int32_t duration;
	uint16_t output_label;
	uint8_t low, domain;
};
struct md_wfst_history {
	struct md_wfst_event event;
	uint16_t parent, depth, next;
	uint8_t marked, state;
};
struct md_wfst_candidate {
	float accumulated_score;
	uint32_t text_key;
	uint16_t frame_age, edge;
	uint8_t current_node_id, source;
};
struct md_wfst_decoder {
	struct md_token tokens[2][MD_WFST_BEAM];
	struct md_wfst_candidate candidates[MD_WFST_CANDIDATES];
	float rank_values[MD_WFST_CANDIDATES];
	struct md_wfst_history history[MD_WFST_HISTORY];
	uint16_t buckets[MD_WFST_BUCKETS], trace[MD_WFST_HISTORY];
	uint16_t keys[MD_WFST_KEYS], selected[MD_WFST_BEAM];
	uint8_t key_epochs[MD_WFST_KEYS], key_epoch;
	uint16_t bucket_keys[MD_WFST_HISTORY];
	uint32_t text_keys[MD_WFST_HISTORY];
	uint16_t text_ids[MD_WFST_HISTORY], text_buckets[MD_WFST_BUCKETS];
	uint16_t text_slots[MD_WFST_HISTORY];
	uint32_t timing_cache[MD_WFST_TIMING_CACHE];
	uint32_t survival_cache_generation[5];
	uint32_t survival_cache_key[5][MD_WFST_SURVIVAL_CACHE];
	double survival_cache[5][MD_WFST_SURVIVAL_CACHE];
	unsigned int text_slot_count;
	unsigned int bucket_count;
	double survival[5], duration_sigma[5];
	float idle_start, idle_stay, idle_threshold, dash_frames,
	    preview_gap_frames;
	uint16_t survival_age[5];
	uint8_t duration_generation[5];
	uint8_t duration_ready_generation[5][MD_WFST_AGES / 32 + 1];
	uint32_t duration_ready[5][MD_WFST_AGES / 32 + 1];
	double duration_mean[5], duration_variance[5];
	int duration_model_valid;
	float continuation[5][MD_WFST_AGES + 1];
	float termination[5][MD_WFST_AGES + 1];
	uint64_t tick, forced_decisions, recoveries, acoustic_commits,
	    text_commits;
	uint32_t free_head, fresh_head, free_count, history_peak, history_high;
	int bank, count, candidate_count, sealed;
	float acquisition_probability[MD_WFST_ACQUISITION];
	uint8_t acquisition_low[MD_WFST_ACQUISITION];
	uint64_t acquisition_start, acquisition_replays, acquisition_drops;
	unsigned int acquisition_head, acquisition_count;
	int acquisition_active, replaying, reuse_lattice;
	float logit_probability, logit_value;
	int logit_rounding, logit_rounding_valid, logit_valid;
};

_Static_assert(MD_WFST_HISTORY > 2 * MD_WFST_BEAM + 1,
	       "History must hold a full frame of survivor events");
_Static_assert(MD_WFST_HISTORY <= UINT16_MAX && MD_WFST_AGES <= UINT16_MAX,
	       "History indices and token ages must fit uint16_t");
_Static_assert(MD_WFST_AGES < (1u << 12),
	       "Duration cache key reserves 12 bits for frame age");
_Static_assert(MD_WFST_HISTORY <= (1u << 14),
	       "Timing cache packs two history indices, tolerance and result");
_Static_assert(MD_WFST_BEAM <= UINT8_MAX,
	       "Candidate source indices must fit uint8_t");
_Static_assert(
    MD_WFST_KEYS > MD_WFST_CANDIDATES && !(MD_WFST_KEYS & (MD_WFST_KEYS - 1)),
    "Candidate index requires a spare slot and power-of-two capacity");
_Static_assert(!(MD_WFST_BUCKETS & (MD_WFST_BUCKETS - 1)),
	       "History index requires power-of-two capacity");
_Static_assert(MD_WFST_SURVIVAL_CACHE > 0 &&
		   !(MD_WFST_SURVIVAL_CACHE & (MD_WFST_SURVIVAL_CACHE - 1)),
	       "Duration survival cache requires power-of-two capacity");
_Static_assert(sizeof(struct md_wfst_decoder) <= 512 * 1024,
	       "WFST state exceeds the per-channel RAM budget");
#endif
