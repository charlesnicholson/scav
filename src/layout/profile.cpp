// The shipped profiles, and the range check every profile passes before use.

#include "scav/scav_layout.h"

#include <array>
#include <cstdint>
#include <cstring>

namespace scav {

namespace {

constexpr int32_t PT{ 16 };  // grid units are 1/16 pt

constexpr scav_profile READABLE{
  .profile_id = 2,
  .profile_version = 28,
  .pad = 8 * PT,
  .rank_sep = 36 * PT,
  .node_sep = 18 * PT,
  .sub_sep = 12 * PT,
  .font_size_grid = 12 * PT,
  .line_height_k_num = 7,
  .line_height_k_den = 5,
  // StateKind order: Normal, Initial, Final, Choice, Junction, Fork, Join,
  // History, DeepHistory. Fork and join bars are thin in x, tall in y.
  .kind_min_w = { 40 * PT,
                  14 * PT,
                  14 * PT,
                  20 * PT,
                  12 * PT,
                  4 * PT,
                  4 * PT,
                  16 * PT,
                  16 * PT },
  .kind_min_h = { 24 * PT,
                  14 * PT,
                  14 * PT,
                  20 * PT,
                  12 * PT,
                  60 * PT,
                  60 * PT,
                  16 * PT,
                  16 * PT },
  .dar_num = 16,
  .dar_den = 10,
  .trybox = 1,
  .sm_tiebreak = 0,
  .w_bends = 512,
  .w_corridor = 48,
  .w_crossings = 512,
  .w_excess_len = 4,
  .w_adjacency = 16,
  .w_label = 768,
  .w_label_near = 48,
  .w_area = 1,
  .w_canvas = 1,
  .w_crowding = 512,
  .w_length = 8,
  .w_transit_bends = 768,
  .w_whitespace = 0,
  .w_backward_starts = 128,
  .w_leaf_aspect = 64,
  .w_inside_len = 16,
  .w_jogs = 768,
  .w_start_offset = 12,
  .w_bar_caps = 256,
  .portfolio_k = 1024,
  .portfolio_m = 1,  // the fast schedule
  .search_cull = 1,
  .kick_rows = 4,
  .refold_pass = 0,
  .candidate_list = 100,
  .kick_outward = 0,
  .kick_rounds = 8,
  .kicks_per_round = 16,
  .jitter_seed = 0,
  .sweep_count = 8,
  .spacing_inflation_cap = 8,
  .spacing_inflation_increment = 2 * PT,
  .lane_reclaim = 1,
};

// Tighter spacing and smaller type than READABLE.
constexpr scav_profile COMPACT{
  .profile_id = 1,
  .profile_version = 28,
  .pad = 4 * PT,
  .rank_sep = 22 * PT,
  .node_sep = 11 * PT,
  .sub_sep = 8 * PT,
  .font_size_grid = 10 * PT,
  .line_height_k_num = 6,
  .line_height_k_den = 5,
  .kind_min_w = { 32 * PT,
                  12 * PT,
                  12 * PT,
                  16 * PT,
                  10 * PT,
                  3 * PT,
                  3 * PT,
                  14 * PT,
                  14 * PT },
  .kind_min_h = { 18 * PT,
                  12 * PT,
                  12 * PT,
                  16 * PT,
                  10 * PT,
                  48 * PT,
                  48 * PT,
                  14 * PT,
                  14 * PT },
  .dar_num = 4,
  .dar_den = 3,
  .trybox = 1,
  .sm_tiebreak = 0,
  .w_bends = 512,
  .w_corridor = 48,
  .w_crossings = 512,
  .w_excess_len = 4,
  .w_adjacency = 16,
  .w_label = 768,
  .w_label_near = 48,
  .w_area = 1,
  .w_canvas = 1,
  .w_crowding = 512,
  .w_length = 8,
  .w_transit_bends = 768,
  .w_whitespace = 0,
  .w_backward_starts = 128,
  .w_leaf_aspect = 64,
  .w_inside_len = 16,
  .w_jogs = 768,
  .w_start_offset = 12,
  .w_bar_caps = 256,
  .portfolio_k = 1024,
  .portfolio_m = 1,  // the fast schedule
  .search_cull = 1,
  .kick_rows = 4,
  .refold_pass = 0,
  .candidate_list = 100,
  .kick_outward = 0,
  .kick_rounds = 8,
  .kicks_per_round = 16,
  .jitter_seed = 0,
  .sweep_count = 8,
  .spacing_inflation_cap = 8,
  .spacing_inflation_increment = 2 * PT,
  .lane_reclaim = 1,
};

bool in_range(int32_t v, int32_t lo, int32_t hi) { return (v >= lo) && (v <= hi); }

// The search fields a named schedule sets.
struct Schedule {
  char const *name;
  int32_t search_cull;
  int32_t portfolio_m;
  int32_t refold_pass;
  int32_t candidate_list;
  int32_t kick_outward;
  int32_t kick_rounds;
  int32_t kicks_per_round;
};

constexpr std::array<Schedule, 3> SCHEDULES{ {
    { .name = "culled",
      .search_cull = 1,
      .portfolio_m = 16,
      .refold_pass = 1,
      .candidate_list = 0,
      .kick_outward = 1,
      .kick_rounds = 0,
      .kicks_per_round = 0 },
    { .name = "full",
      .search_cull = 0,
      .portfolio_m = 16,
      .refold_pass = 1,
      .candidate_list = 0,
      .kick_outward = 1,
      .kick_rounds = 0,
      .kicks_per_round = 0 },
    { .name = "fast",
      .search_cull = 1,
      .portfolio_m = 1,
      .refold_pass = 0,
      .candidate_list = 100,
      .kick_outward = 0,
      .kick_rounds = 8,
      .kicks_per_round = 16 },
} };

}  // namespace

bool profile_named(char const *name, scav_profile &out) {
  if (name == nullptr) { return false; }
  if (std::strcmp(name, "readable") == 0) {
    out = READABLE;
    return true;
  }
  if (std::strcmp(name, "compact") == 0) {
    out = COMPACT;
    return true;
  }
  return false;
}

bool profile_search(char const *name, scav_profile &out) {
  if (name == nullptr) { return false; }
  for (Schedule const &k : SCHEDULES) {
    if (std::strcmp(name, k.name) != 0) { continue; }
    out.search_cull = k.search_cull;
    out.portfolio_m = k.portfolio_m;
    out.refold_pass = k.refold_pass;
    out.candidate_list = k.candidate_list;
    out.kick_outward = k.kick_outward;
    out.kick_rounds = k.kick_rounds;
    out.kicks_per_round = k.kicks_per_round;
    return true;
  }
  return false;
}

bool profile_validate(scav_profile const &p) {
  constexpr int32_t I32_MAX{ 0x7FFF'FFFF };
  bool ok{ in_range(p.profile_id, 0, I32_MAX) && in_range(p.profile_version, 1, I32_MAX) &&
           in_range(p.pad, 0, SPACE_MAX) && in_range(p.rank_sep, 0, SPACE_MAX) &&
           in_range(p.node_sep, 0, SPACE_MAX) && in_range(p.sub_sep, 0, SPACE_MAX) &&
           in_range(p.font_size_grid, 1, SPACE_MAX) &&
           in_range(p.line_height_k_num, 1, 1024) &&
           in_range(p.line_height_k_den, 1, 1024) && in_range(p.dar_num, 1, 1024) &&
           in_range(p.dar_den, 1, 1024) && in_range(p.trybox, 0, 1) &&
           in_range(p.sm_tiebreak, 0, 1) && in_range(p.w_bends, 0, 1024) &&
           in_range(p.w_corridor, 0, 1024) && in_range(p.w_crossings, 0, 1024) &&
           in_range(p.w_excess_len, 0, 1024) && in_range(p.w_adjacency, 0, 1024) &&
           in_range(p.w_label, 0, 1024) && in_range(p.w_label_near, 0, 1024) &&
           in_range(p.w_area, 0, 1024) && in_range(p.w_canvas, 0, 1024) &&
           in_range(p.w_crowding, 0, 1024) && in_range(p.w_length, 0, 1024) &&
           in_range(p.w_transit_bends, 0, 1024) && in_range(p.w_whitespace, 0, 1024) &&
           in_range(p.w_backward_starts, 0, 1024) && in_range(p.w_leaf_aspect, 0, 1024) &&
           in_range(p.w_inside_len, 0, 1024) && in_range(p.w_jogs, 0, 1024) &&
           in_range(p.w_start_offset, 0, 1024) && in_range(p.w_bar_caps, 0, 1024) &&
           in_range(p.portfolio_k, 0, 1 << 20) &&
           in_range(p.portfolio_m, 1, static_cast<int32_t>(LAYOUT_SEARCH_ROWS)) &&
           in_range(p.search_cull, 0, 1) && in_range(p.lane_reclaim, 0, 1) &&
           in_range(p.kick_rows, 1, static_cast<int32_t>(LAYOUT_SEARCH_ROWS)) &&
           in_range(p.refold_pass, 0, 1) && in_range(p.candidate_list, 0, 1000) &&
           in_range(p.kick_outward, 0, 1) && in_range(p.kick_rounds, 0, 1 << 20) &&
           in_range(p.kicks_per_round, 0, 1 << 20) &&
           in_range(p.jitter_seed, 0, I32_MAX) && in_range(p.sweep_count, 0, 1024) &&
           in_range(p.spacing_inflation_cap, 0, 1024) &&
           in_range(p.spacing_inflation_increment, 0, SPACE_MAX) };
  for (int32_t const v : p.kind_min_w) { ok = ok && in_range(v, 0, SPACE_MAX); }
  for (int32_t const v : p.kind_min_h) { ok = ok && in_range(v, 0, SPACE_MAX); }
  return ok;
}

}  // namespace scav
