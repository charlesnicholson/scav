// The shipped profiles load and validate; every bound rejects.

#include "scav/scav_core_c.h"
#include "scav/scav_layout.h"

#include "doctest.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <ostream>

namespace {

using namespace scav;

constexpr uint32_t PROFILE_SIZE{ static_cast<uint32_t>(sizeof(scav_profile)) };

scav_profile named(char const *name) {
  scav_profile p{};
  REQUIRE(profile_named(name, p));
  return p;
}

}  // namespace

TEST_CASE("profile: both shipped profiles load and pass their own validation") {
  for (char const *name : { "compact", "readable" }) {
    CAPTURE(name);
    scav_profile const p{ named(name) };
    CHECK(profile_validate(p));
    CHECK(p.profile_version == 28);
    CHECK(p.lane_reclaim == 1);
    // Both run the fast search: row 0, a candidate list and capped kicks.
    CHECK(p.portfolio_m == 1);
    CHECK(p.search_cull == 1);
    CHECK(p.kick_rows == 4);
    CHECK(p.refold_pass == 0);
    CHECK(p.candidate_list == 100);
    CHECK(p.kick_outward == 0);
    CHECK(p.kick_rounds == 8);
    CHECK(p.kicks_per_round == 16);
    CHECK(p.jitter_seed == 0);
  }
  CHECK(named("compact").profile_id != named("readable").profile_id);
}

TEST_CASE(
    "profile: the fast schedule is the shipped one, and each schedule sets the same "
    "fields") {
  for (char const *name : { "compact", "readable" }) {
    CAPTURE(name);
    scav_profile const shipped{ named(name) };
    scav_profile fast{ shipped };
    REQUIRE(profile_search("fast", fast));
    CHECK(std::memcmp(&fast, &shipped, sizeof(scav_profile)) == 0);

    // Culled differs from fast in its schedule fields alone.
    scav_profile culled{ shipped };
    REQUIRE(profile_search("culled", culled));
    CHECK(profile_validate(culled));
    CHECK(culled.search_cull == 1);
    CHECK(culled.portfolio_m == 16);
    CHECK(culled.refold_pass == 1);
    CHECK(culled.candidate_list == 0);
    CHECK(culled.kick_outward == 1);
    CHECK(culled.kick_rounds == 0);
    CHECK(culled.kicks_per_round == 0);
    scav_profile undone{ culled };
    undone.portfolio_m = shipped.portfolio_m;
    undone.refold_pass = shipped.refold_pass;
    undone.candidate_list = shipped.candidate_list;
    undone.kick_outward = shipped.kick_outward;
    undone.kick_rounds = shipped.kick_rounds;
    undone.kicks_per_round = shipped.kicks_per_round;
    CHECK(std::memcmp(&undone, &shipped, sizeof(scav_profile)) == 0);

    // Full differs from culled in `search_cull` alone.
    scav_profile full{ shipped };
    REQUIRE(profile_search("full", full));
    CHECK(profile_validate(full));
    CHECK(full.search_cull == 0);
    full.search_cull = culled.search_cull;
    CHECK(std::memcmp(&full, &culled, sizeof(scav_profile)) == 0);

    // A schedule overwrites another's fields whole.
    REQUIRE(profile_search("fast", culled));
    CHECK(std::memcmp(&culled, &shipped, sizeof(scav_profile)) == 0);
  }
}

TEST_CASE("profile: an unknown schedule is refused and writes nothing") {
  scav_profile p{ named("readable") };
  scav_profile const was{ p };
  CHECK(!profile_search("deep", p));
  CHECK(!profile_search(nullptr, p));
  CHECK(std::memcmp(&p, &was, sizeof(scav_profile)) == 0);
}

TEST_CASE("profile: an unknown name is refused and writes nothing") {
  scav_profile p{};
  p.pad = 77;
  CHECK(!profile_named("ornate", p));
  CHECK(!profile_named(nullptr, p));
  CHECK(p.pad == 77);
}

TEST_CASE("profile: every bound rejects out of range") {
  struct Poke {
    char const *what;
    int32_t scav_profile::*field;
    int32_t bad_low, bad_high;
  };
  // One below the floor and one above the ceiling per scalar field.
  constexpr int32_t I32_MAX{ 0x7FFF'FFFF };
  std::array const pokes{
    Poke{ .what = "profile_id",
          .field = &scav_profile::profile_id,
          .bad_low = -1,
          .bad_high = I32_MAX },
    Poke{ .what = "profile_version",
          .field = &scav_profile::profile_version,
          .bad_low = 0,
          .bad_high = I32_MAX },
    Poke{ .what = "pad",
          .field = &scav_profile::pad,
          .bad_low = -1,
          .bad_high = SPACE_MAX + 1 },
    Poke{ .what = "font_size_grid",
          .field = &scav_profile::font_size_grid,
          .bad_low = 0,
          .bad_high = SPACE_MAX + 1 },
    Poke{ .what = "line_height_k_num",
          .field = &scav_profile::line_height_k_num,
          .bad_low = 0,
          .bad_high = 1025 },
    Poke{ .what = "line_height_k_den",
          .field = &scav_profile::line_height_k_den,
          .bad_low = 0,
          .bad_high = 1025 },
    Poke{ .what = "dar_num",
          .field = &scav_profile::dar_num,
          .bad_low = 0,
          .bad_high = 1025 },
    Poke{ .what = "dar_den",
          .field = &scav_profile::dar_den,
          .bad_low = 0,
          .bad_high = 1025 },
    Poke{ .what = "trybox", .field = &scav_profile::trybox, .bad_low = -1, .bad_high = 2 },
    Poke{ .what = "sm_tiebreak",
          .field = &scav_profile::sm_tiebreak,
          .bad_low = -1,
          .bad_high = 2 },
    Poke{ .what = "w_bends",
          .field = &scav_profile::w_bends,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "w_label_near",
          .field = &scav_profile::w_label_near,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "w_crowding",
          .field = &scav_profile::w_crowding,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "w_length",
          .field = &scav_profile::w_length,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "w_transit_bends",
          .field = &scav_profile::w_transit_bends,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "w_whitespace",
          .field = &scav_profile::w_whitespace,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "w_leaf_aspect",
          .field = &scav_profile::w_leaf_aspect,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "w_inside_len",
          .field = &scav_profile::w_inside_len,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "w_jogs",
          .field = &scav_profile::w_jogs,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "w_start_offset",
          .field = &scav_profile::w_start_offset,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "w_bar_caps",
          .field = &scav_profile::w_bar_caps,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "w_area",
          .field = &scav_profile::w_area,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "w_canvas",
          .field = &scav_profile::w_canvas,
          .bad_low = -1,
          .bad_high = 1025 },
    // Zero turns Level 1 off; the ceiling is 2^20.
    Poke{ .what = "portfolio_k",
          .field = &scav_profile::portfolio_k,
          .bad_low = -1,
          .bad_high = (1 << 20) + 1 },
    // The Level 2 table has 16 rows.
    Poke{ .what = "portfolio_m",
          .field = &scav_profile::portfolio_m,
          .bad_low = 0,
          .bad_high = 17 },
    Poke{ .what = "search_cull",
          .field = &scav_profile::search_cull,
          .bad_low = -1,
          .bad_high = 2 },
    Poke{ .what = "kick_rows",
          .field = &scav_profile::kick_rows,
          .bad_low = 0,
          .bad_high = 17 },
    Poke{ .what = "refold_pass",
          .field = &scav_profile::refold_pass,
          .bad_low = -1,
          .bad_high = 2 },
    Poke{ .what = "candidate_list",
          .field = &scav_profile::candidate_list,
          .bad_low = -1,
          .bad_high = 1001 },
    Poke{ .what = "kick_outward",
          .field = &scav_profile::kick_outward,
          .bad_low = -1,
          .bad_high = 2 },
    Poke{ .what = "kick_rounds",
          .field = &scav_profile::kick_rounds,
          .bad_low = -1,
          .bad_high = (1 << 20) + 1 },
    Poke{ .what = "kicks_per_round",
          .field = &scav_profile::kicks_per_round,
          .bad_low = -1,
          .bad_high = (1 << 20) + 1 },
    // Any nonnegative seed.
    Poke{ .what = "jitter_seed",
          .field = &scav_profile::jitter_seed,
          .bad_low = -1,
          .bad_high = I32_MAX },
    Poke{ .what = "sweep_count",
          .field = &scav_profile::sweep_count,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "spacing_inflation_cap",
          .field = &scav_profile::spacing_inflation_cap,
          .bad_low = -1,
          .bad_high = 1025 },
    Poke{ .what = "spacing_inflation_increment",
          .field = &scav_profile::spacing_inflation_increment,
          .bad_low = -1,
          .bad_high = SPACE_MAX + 1 },
    Poke{ .what = "lane_reclaim",
          .field = &scav_profile::lane_reclaim,
          .bad_low = -1,
          .bad_high = 2 },
  };
  for (Poke const &poke : pokes) {
    CAPTURE(poke.what);
    scav_profile low{ named("readable") };
    low.*poke.field = poke.bad_low;
    CHECK(!profile_validate(low));
    scav_profile high{ named("readable") };
    high.*poke.field = poke.bad_high;
    // A `bad_high` of I32_MAX marks a field with no ceiling; it validates.
    CHECK(profile_validate(high) == (poke.bad_high == I32_MAX));
  }

  scav_profile kinds{ named("readable") };
  kinds.kind_min_w[5] = -1;
  CHECK(!profile_validate(kinds));
  kinds = named("readable");
  kinds.kind_min_h[8] = SPACE_MAX + 1;
  CHECK(!profile_validate(kinds));
}

TEST_CASE("profile: the C surface round-trips named, validate, and null args") {
  scav_profile p{};
  REQUIRE(scav_profile_named("compact", &p, PROFILE_SIZE) == SCAV_OK);
  CHECK(scav_profile_validate(&p, PROFILE_SIZE) == SCAV_OK);
  p.dar_num = 0;
  CHECK(scav_profile_validate(&p, PROFILE_SIZE) == SCAV_E_INVALID_ARG);
  CHECK(scav_profile_named("ornate", &p, PROFILE_SIZE) == SCAV_E_INVALID_ARG);
  CHECK(scav_profile_named(nullptr, &p, PROFILE_SIZE) == SCAV_E_INVALID_ARG);
  CHECK(scav_profile_named("compact", nullptr, PROFILE_SIZE) == SCAV_E_INVALID_ARG);
  CHECK(scav_profile_validate(nullptr, PROFILE_SIZE) == SCAV_E_INVALID_ARG);

  REQUIRE(scav_profile_named("compact", &p, PROFILE_SIZE) == SCAV_OK);
  REQUIRE(scav_profile_search("culled", &p, PROFILE_SIZE) == SCAV_OK);
  CHECK(p.portfolio_m == 16);
  CHECK(p.kicks_per_round == 0);
  CHECK(scav_profile_search("deep", &p, PROFILE_SIZE) == SCAV_E_INVALID_ARG);
  CHECK(scav_profile_search(nullptr, &p, PROFILE_SIZE) == SCAV_E_INVALID_ARG);
  CHECK(scav_profile_search("fast", nullptr, PROFILE_SIZE) == SCAV_E_INVALID_ARG);
  CHECK(scav_profile_search("fast", &p, PROFILE_SIZE - 1) == SCAV_E_ABI);
  CHECK(p.portfolio_m == 16);
}
