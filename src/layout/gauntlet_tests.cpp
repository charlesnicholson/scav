// One layout element per chart, held to the properties a reader checks.

#include "core/tests/corpus.h"
#include "layout/cost.h"
#include "layout/decompose.h"
#include "layout/geom.h"
#include "layout/order.h"
#include "layout/reclaim.h"
#include "layout/route.h"
#include "layout/router.h"
#include "layout/size.h"
#include "layout/tests/trace_record.h"
#include "layout/trace.h"
#include "scav/scav_core.h"
#include "scav/scav_layout.h"
#include "scav/scav_layout_c.h"
#include "scav_int.h"
#include "scav_pod_vector.h"

#include "doctest.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scav {

// Portfolio row `index` as a delta from `p`; defined in `layout.cpp` under SCAV_INTERNAL.
Row search_row(scav_profile const &p, uint32_t index);
// Phase 1, sizing and the facing pass from `pins`; a `layout.cpp` test hook.
bool layout_test_laid_ordering(Chart const &c,
                               SplitGraph const &g,
                               scav_spaces const &s,
                               scav_profile const &p,
                               Row const &row,
                               SearchPins const &pins,
                               SubmachineOrders &laid,
                               SizedLayout &sized,
                               SearchPins &turned);
void layout_test_unlisted_rows(bool on);

}  // namespace scav

namespace {

using namespace scav;

constexpr uint32_t PROFILE_SIZE{ static_cast<uint32_t>(sizeof(scav_profile)) };

scav_profile readable() {
  scav_profile p{};
  REQUIRE(scav_profile_named("readable", &p, PROFILE_SIZE) == SCAV_OK);
  return p;
}

scav_profile compact() {
  scav_profile p{};
  REQUIRE(scav_profile_named("compact", &p, PROFILE_SIZE) == SCAV_OK);
  return p;
}

using scav::test::GAUNTLET;

// One chart, laid out: the pieces every property below reads.
struct Laid {
  Chart c;
  SplitGraph g;
  SubmachineOrders o;
  SizedLayout z;
  Routes r;
  SearchPins pins;            // the kept drawing's pins
  SearchPins turned;          // `pins` with the facing pass's turns
  uint32_t tuple{ INVALID };  // the portfolio row the run kept
  uint32_t lane_moves{ 0 };   // segments nudging moved onto a lane
  uint32_t unplaced{ 0 };     // path boxes that took the centred placement
};

// `p` with one portfolio row and no bounded moves: row 0 unsearched, the caller's tuple.
scav_profile one_row(scav_profile const &p) {
  scav_profile out{ p };
  out.portfolio_m = 1;
  out.portfolio_k = 0;
  return out;
}

// Searches each row with its candidate list only while in scope.
struct ListedOnly {
  ListedOnly() { layout_test_unlisted_rows(false); }
  ListedOnly(ListedOnly const &) = delete;
  ListedOnly &operator=(ListedOnly const &) = delete;
  ~ListedOnly() { layout_test_unlisted_rows(true); }
};

// Requires column `name` to equal `rows` word for word; geometry PODs are padding-free
// int32 blocks.
template <typename V>
void column_holds(Chart const &c, char const *name, V const &rows) {
  using T = V::value_type;
  static_assert((sizeof(T) % sizeof(int32_t)) == 0, "geometry PODs are int32 blocks");
  constexpr uint32_t WORDS{ sizeof(T) / sizeof(int32_t) };
  ColumnId const id{ column_find(c, name) };
  REQUIRE(id.v != INVALID);
  REQUIRE(column_count(c, id) == static_cast<uint32_t>(rows.size()));
  for (uint32_t i = 0; i < rows.size(); ++i) {
    std::array<int32_t, WORDS> want{};
    std::array<int32_t, WORDS> got{};
    std::memcpy(want.data(), &rows[i], sizeof(T));
    std::memcpy(got.data(),
                column_data(c, id) + (static_cast<size_t>(i) * sizeof(T)),
                sizeof(T));
    CAPTURE(name);
    CAPTURE(i);
    REQUIRE(want == got);
  }
}

// `layout_run` on `name`, then the phases re-run for the row it kept; `s` and `seed` are
// the run's space requests and starting pins, and every `external` transition takes
// `external_as`.
void lay(char const *name,
         scav_profile const &p,
         Laid &out,
         scav_spaces const &s,
         SearchPins const *seed,
         TransKind external_as = TransKind::External) {
  scav_router_id id{};
  REQUIRE(router_by_name(reinterpret_cast<scav_byte const *>("orthogonal"), 10, id));
  std::string path{ SCAV_TEST_DATA_DIR "/charts/gauntlet/" };
  path += name;
  Loader loader;
  std::vector<Diagnostic> diags;
  std::string failed;
  REQUIRE(load_file(path.c_str(), loader, out.c, diags, failed));
  for (Transition &tr : out.c.transitions) {
    if (tr.kind == TransKind::External) { tr.kind = external_as; }
  }

  std::vector<scav_placed> placed;
  scav_layout_opts const o{ .profile = p, .router = id, .threads = 0 };
  SearchPins &pins{ out.pins };
  REQUIRE(layout_run(out.c,
                     s,
                     o,
                     placed,
                     diags,
                     nullptr,
                     &out.tuple,
                     INVALID,
                     nullptr,
                     &pins,
                     seed));
  CHECK(diags.empty());  // RouteDegraded included

  Row const row{ search_row(p, out.tuple) };
  scav_profile const &knobs{ row.knobs };
  out.g = decompose(out.c);
  // Re-derives the kept drawing from its row and pins: phases 1 and 2 with the facing
  // pass, then routing, which reads the pins too, the lane reclaim and the labels.
  REQUIRE(
      layout_test_laid_ordering(out.c, out.g, s, p, row, pins, out.o, out.z, out.turned));
  TraceRecord routed;
  trace_sink_set(&routed);
  out.r = route_transitions(out.c,
                            out.g,
                            out.o,
                            out.z,
                            s,
                            knobs,
                            *router_at(id),
                            0,
                            nullptr,
                            nullptr,
                            &pins,
                            false);
  reclaim_lanes(out.c, out.o, s, knobs, out.z, out.r);
  trace_sink_set(nullptr);
  out.lane_moves = static_cast<uint32_t>(std::ranges::count_if(
      routed.events(),
      [](TraceEvent const &e) { return e.kind == TraceKind::LaneAssigned; }));
  out.unplaced =
      place_labels(out.c, out.g, out.z, s, out.r.route, out.r.points, knobs, out.r.placed);
  column_holds(out.c, "scav.geom.state", out.z.state);
  column_holds(out.c, "scav.geom.sub", out.z.sub);
  column_holds(out.c, "scav.geom.point", out.r.points);
  column_holds(out.c, "scav.geom.route", out.r.route);
  column_holds(out.c, "scav.geom.port", out.r.port);
  column_holds(out.c, "scav.geom.portslot", out.r.slots);
}

// With no spaces or seed, each chart and profile is laid out once per process; a hit
// copies it.
void lay(char const *name, scav_profile const &p, Laid &out) {
  static std::map<std::string, Laid> laid;
  std::string key{ name };
  key.append(reinterpret_cast<char const *>(&p), sizeof p);  // a flat POD of int32_t
  auto it{ laid.find(key) };
  if (it == laid.end()) {
    Laid fresh;
    lay(name, p, fresh, {}, nullptr);
    it = laid.emplace(std::move(key), std::move(fresh)).first;
  }
  out = it->second;
}

// Tier-0 geometry predicates, implemented independently of the scorer.
Wide orient(scav_point a, scav_point b, scav_point c) {
  return ((Wide{ b.x } - a.x) * (Wide{ c.y } - a.y)) -
         ((Wide{ b.y } - a.y) * (Wide{ c.x } - a.x));
}

bool crosses(scav_point a, scav_point b, scav_point c, scav_point d) {
  Wide const d1{ orient(a, b, c) };
  Wide const d2{ orient(a, b, d) };
  Wide const d3{ orient(c, d, a) };
  Wide const d4{ orient(c, d, b) };
  if ((d1 == 0) || (d2 == 0) || (d3 == 0) || (d4 == 0)) { return false; }
  return ((d1 > 0) != (d2 > 0)) && ((d3 > 0) != (d4 > 0));
}

bool strictly_inside(scav_point at, scav_rect const &r) {
  return (at.x > r.x) && (at.x < (r.x + r.w)) && (at.y > r.y) && (at.y < (r.y + r.h));
}

bool enters(scav_point a, scav_point b, scav_rect const &r) {
  if (strictly_inside(a, r) || strictly_inside(b, r)) { return true; }
  scav_point const tl{ .x = r.x, .y = r.y };
  scav_point const tr{ .x = r.x + r.w, .y = r.y };
  scav_point const bl{ .x = r.x, .y = r.y + r.h };
  scav_point const br{ .x = r.x + r.w, .y = r.y + r.h };
  return crosses(a, b, tl, tr) || crosses(a, b, bl, br) || crosses(a, b, tl, bl) ||
         crosses(a, b, tr, br);
}

bool ancestor(Chart const &c, StateId maybe, StateId of) {
  for (StateId at{ of }; at.v != INVALID;
       at = c.submachines[c.states[at.v].parent.v].owner) {
    if (at == maybe) { return true; }
  }
  return false;
}

bool on_border(scav_point at, scav_rect const &r) {
  bool const in_x{ (at.x >= r.x) && (at.x <= (r.x + r.w)) };
  bool const in_y{ (at.y >= r.y) && (at.y <= (r.y + r.h)) };
  return (in_x && in_y) && ((at.x == r.x) || (at.x == (r.x + r.w)) || (at.y == r.y) ||
                            (at.y == (r.y + r.h)));
}

// Whether `at` is on one of `r`'s two long faces; corners belong to the caps.
bool on_long_face(scav_point at, scav_rect const &r) {
  if (r.w < r.h) {
    return ((at.x == r.x) || (at.x == (r.x + r.w))) && (at.y > r.y) &&
           (at.y < (r.y + r.h));
  }
  return ((at.y == r.y) || (at.y == (r.y + r.h))) && (at.x > r.x) && (at.x < (r.x + r.w));
}

// The overlap of two collinear axis-aligned segments, zero unless they meet in
// more than a point.
Wide run_shared(scav_point a, scav_point b, scav_point c, scav_point d) {
  if ((a.y == b.y) && (c.y == d.y) && (a.y == c.y)) {
    return imax(Wide{ 0 },
                Wide{ imin(imax(a.x, b.x), imax(c.x, d.x)) } -
                    imax(imin(a.x, b.x), imin(c.x, d.x)));
  }
  if ((a.x == b.x) && (c.x == d.x) && (a.x == c.x)) {
    return imax(Wide{ 0 },
                Wide{ imin(imax(a.y, b.y), imax(c.y, d.y)) } -
                    imax(imin(a.y, b.y), imin(c.y, d.y)));
  }
  return 0;
}

// `through`: segments entering a live box other than an endpoint or an ancestor of one;
// `back`: legs collinear with and opposite to the leg before.
void shape_counts(Laid const &l, uint32_t &through, uint32_t &back);

uint32_t state_named(Chart const &c, std::string_view name) {
  for (uint32_t st = 0; st < c.states.size(); ++st) {
    if (chart_string(c, c.states[st].name) == name) { return st; }
  }
  return INVALID;
}

// Indices of live states: the boxes routes avoid and end on.
std::vector<uint32_t> live_of(Chart const &c) {
  std::vector<uint32_t> live;
  for (uint32_t st = 0; st < c.states.size(); ++st) {
    if (c.states[st].live != 0) { live.push_back(st); }
  }
  return live;
}

void shape_counts(Laid const &l, uint32_t &through, uint32_t &back) {
  std::vector<uint32_t> const live{ live_of(l.c) };
  through = 0;
  back = 0;
  for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
    scav_span const route{ l.r.route[t] };
    Transition const &tr{ l.c.transitions[t] };
    for (uint32_t k = 0; (k + 1) < route.len; ++k) {
      scav_point const a{ l.r.points[route.off + k] };
      scav_point const b{ l.r.points[route.off + k + 1] };
      for (uint32_t const st : live) {
        if ((st == tr.src.v) || (st == tr.dst.v)) { continue; }
        if (ancestor(l.c, { st }, tr.src) || ancestor(l.c, { st }, tr.dst)) { continue; }
        through += enters(a, b, l.z.state[st]) ? 1U : 0U;
      }
    }
    for (uint32_t k = 0; (k + 2) < route.len; ++k) {
      scav_point const a{ l.r.points[route.off + k] };
      scav_point const b{ l.r.points[route.off + k + 1] };
      scav_point const c{ l.r.points[route.off + k + 2] };
      back += (((a.x == b.x) && (b.x == c.x) && ((b.y > a.y) == (b.y > c.y))) ||
               ((a.y == b.y) && (b.y == c.y) && ((b.x > a.x) == (b.x > c.x))))
                  ? 1U
                  : 0U;
    }
  }
}

// Counts fork and join bars with a face holding inbound and outbound ends, or with one
// direction's ends on both long faces.
uint32_t sideless_bars(Laid const &l) {
  uint32_t bad{ 0 };
  for (uint32_t st = 0; st < l.c.states.size(); ++st) {
    StateKind const kind{ l.c.states[st].kind };
    if ((kind != StateKind::Fork) && (kind != StateKind::Join)) { continue; }
    scav_rect const box{ l.z.state[st] };
    std::array<std::array<bool, 2>, 4> held{};  // per face, outbound then inbound
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      scav_span const route{ l.r.route[t] };
      if (route.len < 2) { continue; }
      Transition const &tr{ l.c.transitions[t] };
      for (uint32_t in = 0; in < 2; ++in) {
        if (((in == 0) ? tr.src.v : tr.dst.v) != st) { continue; }
        scav_point const at{ l.r.points[route.off + ((in == 0) ? 0 : (route.len - 1))] };
        uint32_t face{ 3 };
        if (at.x == box.x) {
          face = 0;
        } else if (at.x == (box.x + box.w)) {
          face = 1;
        } else if (at.y == box.y) {
          face = 2;
        }
        held[face][in] = true;
      }
    }
    uint32_t const a{ (box.w < box.h) ? 0U : 2U };  // the long faces
    bool mixed{ false };
    for (std::array<bool, 2> const &f : held) { mixed = mixed || (f[0] && f[1]); }
    bool const split{ (held[a][0] && held[a + 1][0]) || (held[a][1] && held[a + 1][1]) };
    bad += (mixed || split) ? 1U : 0U;
  }
  return bad;
}

// Counts route ends at a fork or join bar that are off its two long faces.
uint32_t capped_branches(Laid const &l) {
  uint32_t capped{ 0 };
  for (uint32_t st = 0; st < l.c.states.size(); ++st) {
    StateKind const kind{ l.c.states[st].kind };
    if ((kind != StateKind::Fork) && (kind != StateKind::Join)) { continue; }
    scav_rect const box{ l.z.state[st] };
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      scav_span const route{ l.r.route[t] };
      if (route.len < 2) { continue; }
      Transition const &tr{ l.c.transitions[t] };
      if (tr.src.v == st) { capped += on_long_face(l.r.points[route.off], box) ? 0U : 1U; }
      if (tr.dst.v == st) {
        capped += on_long_face(l.r.points[route.off + route.len - 1], box) ? 0U : 1U;
      }
    }
  }
  return capped;
}

}  // namespace

TEST_CASE("gauntlet: no element routes an edge through a box" *
          doctest::test_suite("full")) {
  for (char const *name : GAUNTLET) {
    for (scav_profile const &p : { readable(), compact() }) {
      CAPTURE(name);
      CAPTURE(p.profile_id);
      Laid l;
      lay(name, p, l);
      std::vector<uint32_t> const live{ live_of(l.c) };
      for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
        scav_span const route{ l.r.route[t] };
        Transition const &tr{ l.c.transitions[t] };
        for (uint32_t k = 0; (k + 1) < route.len; ++k) {
          scav_point const a{ l.r.points[route.off + k] };
          scav_point const b{ l.r.points[route.off + k + 1] };
          for (uint32_t const st : live) {
            // Endpoint boxes and their ancestors are exempt.
            if ((st == tr.src.v) || (st == tr.dst.v)) { continue; }
            if (ancestor(l.c, { st }, tr.src) || ancestor(l.c, { st }, tr.dst)) {
              continue;
            }
            CAPTURE(t);
            CAPTURE(st);
            CHECK_FALSE(enters(a, b, l.z.state[st]));
          }
        }
      }
    }
  }
}

TEST_CASE("gauntlet: every route is axis-aligned, forward, and reaches its ends" *
          doctest::test_suite("full")) {
  for (char const *name : GAUNTLET) {
    for (scav_profile const &p : { readable(), compact() }) {
      CAPTURE(name);
      CAPTURE(p.profile_id);
      Laid l;
      lay(name, p, l);
      for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
        CAPTURE(t);
        CHECK(l.r.failed[t] == 0);  // `lay` also checks `diags` is empty
        scav_span const route{ l.r.route[t] };
        if (l.g.trans_segments[t].len == 0) {
          CHECK(route.len == 0);
          continue;
        }
        REQUIRE(route.len >= 2);
        for (uint32_t k = 0; (k + 1) < route.len; ++k) {
          scav_point const a{ l.r.points[route.off + k] };
          scav_point const b{ l.r.points[route.off + k + 1] };
          CAPTURE(k);
          CHECK((a.x == b.x) != (a.y == b.y));  // axis-aligned and not a point
        }
        // Consecutive collinear legs run in the same direction.
        for (uint32_t k = 0; (k + 2) < route.len; ++k) {
          scav_point const a{ l.r.points[route.off + k] };
          scav_point const b{ l.r.points[route.off + k + 1] };
          scav_point const c{ l.r.points[route.off + k + 2] };
          CAPTURE(k);
          CHECK_FALSE(((a.x == b.x) && (b.x == c.x) && ((b.y > a.y) == (b.y > c.y))));
          CHECK_FALSE(((a.y == b.y) && (b.y == c.y) && ((b.x > a.x) == (b.x > c.x))));
        }
      }
    }
  }
}

TEST_CASE("gauntlet: an end on an inscribed glyph is at the middle of a face" *
          doctest::test_suite("full")) {
  // An inscribed glyph touches its box only at the four face midpoints.
  for (char const *name : GAUNTLET) {
    for (scav_profile const &p : { readable(), compact() }) {
      CAPTURE(name);
      CAPTURE(p.profile_id);
      Laid l;
      lay(name, p, l);
      for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
        scav_span const route{ l.r.route[t] };
        if (route.len < 2) { continue; }
        Transition const &tr{ l.c.transitions[t] };
        for (uint32_t const end : { 0U, 1U }) {
          StateId const of{ (end == 0) ? tr.src : tr.dst };
          if (!kind_inscribed(l.c.states[of.v].kind)) { continue; }
          scav_rect const box{ l.z.state[of.v] };
          scav_point const at{
            l.r.points[route.off + ((end == 0) ? 0 : (route.len - 1))]
          };
          if (!on_border(at, box)) { continue; }  // an inner face, exempt
          CAPTURE(t);
          CAPTURE(end);
          bool const middle{ ((at.x == box.x) || (at.x == (box.x + box.w)))
                                 ? (at.y == (box.y + floor_div(box.h, 2)))
                                 : (at.x == (box.x + floor_div(box.w, 2))) };
          CHECK(middle);
        }
      }
    }
  }
}

TEST_CASE("gauntlet: an arrowhead is never inked over another route's own end" *
          doctest::test_suite("full")) {
  // No route ends where another starts; arrivals on a glyph may share its one point.
  for (char const *name : GAUNTLET) {
    for (scav_profile const &p : { readable(), compact() }) {
      CAPTURE(name);
      CAPTURE(p.profile_id);
      Laid l;
      lay(name, p, l);
      for (uint32_t a = 0; a < l.c.transitions.size(); ++a) {
        scav_span const one{ l.r.route[a] };
        if (one.len < 2) { continue; }
        for (uint32_t b = 0; b < l.c.transitions.size(); ++b) {
          scav_span const two{ l.r.route[b] };
          if ((a == b) || (two.len < 2)) { continue; }
          CAPTURE(a);
          CAPTURE(b);
          CHECK_FALSE(same(l.r.points[one.off + one.len - 1], l.r.points[two.off]));
        }
      }
    }
  }
}

TEST_CASE("gauntlet: a fork's bar is used along its length, not at one point") {
  // Each bar's ends sit at two or more distinct points on its long faces, and no arrival
  // shares a point with a departure.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("fork.scav", p, l);
    for (StateKind const kind : { StateKind::Fork, StateKind::Join }) {
      uint32_t bar{ INVALID };
      for (uint32_t st = 0; st < l.c.states.size(); ++st) {
        if (l.c.states[st].kind == kind) { bar = st; }
      }
      REQUIRE(bar != INVALID);
      CAPTURE(static_cast<uint32_t>(kind));
      scav_rect const box{ l.z.state[bar] };
      std::vector<scav_point> leaves;
      std::vector<scav_point> arrives;
      for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
        scav_span const route{ l.r.route[t] };
        if (route.len < 2) { continue; }
        Transition const &tr{ l.c.transitions[t] };
        if (tr.src.v == bar) { leaves.push_back(l.r.points[route.off]); }
        if (tr.dst.v == bar) { arrives.push_back(l.r.points[route.off + route.len - 1]); }
      }
      // One in and three out of the fork, three in and one out of the join.
      CHECK((leaves.size() + arrives.size()) == 4);
      for (scav_point const &a : arrives) {
        for (scav_point const &b : leaves) { CHECK_FALSE(same(a, b)); }
      }
      std::vector<scav_point> seats;
      for (std::vector<scav_point> const &side : { leaves, arrives }) {
        for (scav_point const &at : side) {
          // Only long-face ends count as seats; the open-shapes test counts cap ends.
          CHECK(on_border(at, box));
          if (!on_long_face(at, box)) { continue; }
          bool fresh{ true };
          for (scav_point const &had : seats) { fresh = fresh && !same(at, had); }
          if (fresh) { seats.push_back(at); }
        }
      }
      CHECK(seats.size() >= 2);
    }
  }
}

TEST_CASE(
    "gauntlet: a fork or join bar is entered on one long face and left by the other") {
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("fork.scav", p, l);
    CHECK(sideless_bars(l) == 0);
  }
}

TEST_CASE("gauntlet: two states each other's target are two lines") {
  // `Up -> Down` and `Down -> Up` project onto one point of one face at each end.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("mutual.scav", p, l);
    uint32_t up{ INVALID };
    uint32_t down{ INVALID };
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      Transition const &tr{ l.c.transitions[t] };
      if (l.c.states[tr.src.v].name.len == 0) { continue; }
      std::string_view const from{ chart_string(l.c, l.c.states[tr.src.v].name) };
      std::string_view const to{ chart_string(l.c, l.c.states[tr.dst.v].name) };
      if ((from == "Up") && (to == "Down")) { up = t; }
      if ((from == "Down") && (to == "Up")) { down = t; }
    }
    REQUIRE(up != INVALID);
    REQUIRE(down != INVALID);
    scav_span const a{ l.r.route[up] };
    scav_span const b{ l.r.route[down] };
    CHECK_FALSE(same(l.r.points[a.off], l.r.points[b.off + b.len - 1]));
    CHECK_FALSE(same(l.r.points[b.off], l.r.points[a.off + a.len - 1]));
    for (uint32_t i = 0; i < a.len; ++i) {
      for (uint32_t j = 0; j < b.len; ++j) {
        CAPTURE(i);
        CAPTURE(j);
        CHECK_FALSE(same(l.r.points[a.off + i], l.r.points[b.off + j]));
      }
    }
    Wide shared{ 0 };  // collinear overlap of the two routes
    for (uint32_t i = 0; (i + 1) < a.len; ++i) {
      for (uint32_t j = 0; (j + 1) < b.len; ++j) {
        shared += run_shared(l.r.points[a.off + i],
                             l.r.points[a.off + i + 1],
                             l.r.points[b.off + j],
                             l.r.points[b.off + j + 1]);
      }
    }
    CHECK(shared == 0);
  }
}

TEST_CASE("gauntlet: a transition and its return are two straight legs an em apart") {
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("roundtrip.scav", p, l);
    uint32_t there{ INVALID };
    uint32_t back{ INVALID };
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      Transition const &tr{ l.c.transitions[t] };
      if (l.c.states[tr.src.v].name.len == 0) { continue; }
      std::string_view const from{ chart_string(l.c, l.c.states[tr.src.v].name) };
      std::string_view const to{ chart_string(l.c, l.c.states[tr.dst.v].name) };
      if ((from == "Ready") && (to == "Busy")) { there = t; }
      if ((from == "Busy") && (to == "Ready")) { back = t; }
    }
    REQUIRE(there != INVALID);
    REQUIRE(back != INVALID);
    scav_span const a{ l.r.route[there] };
    scav_span const b{ l.r.route[back] };
    REQUIRE(a.len == 2);
    REQUIRE(b.len == 2);
    scav_point const a0{ l.r.points[a.off] };
    scav_point const a1{ l.r.points[a.off + 1] };
    scav_point const b0{ l.r.points[b.off] };
    scav_point const b1{ l.r.points[b.off + 1] };
    bool const vertical{ a0.x == a1.x };
    CHECK(vertical == (b0.x == b1.x));
    Wide const gap{ vertical ? (Wide{ b0.x } - a0.x) : (Wide{ b0.y } - a0.y) };
    Wide const apart{ (gap < 0) ? -gap : gap };
    CAPTURE(apart);
    CHECK(apart >= p.font_size_grid);
    CHECK(cost_columns(l.c, l.g, p).crowding == 0);
  }
}

TEST_CASE("gauntlet: an endpoint that is also a crossing is one point, not two" *
          doctest::test_suite("full")) {
  // A port slot on an endpoint's own border is that end's route point, except on an
  // external route, where the leg between them is a loop.
  for (char const *name : GAUNTLET) {
    for (scav_profile const &p : { readable(), compact() }) {
      CAPTURE(name);
      CAPTURE(p.profile_id);
      Laid l;
      lay(name, p, l);
      for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
        scav_span const route{ l.r.route[t] };
        scav_span const ports{ l.r.port[t] };
        if (route.len < 2) { continue; }
        Span const segs{ l.g.trans_segments[t] };
        Transition const &tr{ l.c.transitions[t] };
        // One slot per crossing, in segment order.
        REQUIRE(ports.len == (segs.len - 1));
        for (uint32_t k = 0; k < ports.len; ++k) {
          StateId const on{ l.g.ports[l.g.segments[segs.off + k].dst_port].state };
          scav_port_slot const slot{ l.r.slots[ports.off + k] };
          scav_point const at{ .x = slot.x, .y = slot.y };
          CAPTURE(t);
          CAPTURE(k);
          bool const loop{ tr.kind == TransKind::External };
          if (on == tr.src) { CHECK(same(l.r.points[route.off], at) != loop); }
          if (on == tr.dst) {
            CHECK(same(l.r.points[route.off + route.len - 1], at) != loop);
          }
        }
      }
    }
  }
}

TEST_CASE(
    "gauntlet: an out-of-machine label is drawn in the submachine holding both ends") {
  // The root alone holds both ends; the label sits within a leader of the route's root
  // leg, nearer it than the leg inside `Right`.
  for (scav_profile const &p :
       { readable(), compact(), one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    CAPTURE(p.portfolio_m);
    Laid bare;
    lay("crossing.scav", p, bare);
    uint32_t t{ INVALID };
    for (uint32_t k = 0; k < bare.c.transitions.size(); ++k) {
      if (bare.c.transitions[k].label.len != 0) { t = k; }
    }
    REQUIRE(t != INVALID);
    // Wider than `rank_sep` at either profile.
    scav_path_box const box{ .subject = t, .w = 1511, .h = 269, .order = 0 };
    scav_spaces const spaces{ .path_box = &box, .n_path_box = 1 };
    Laid l;
    lay("crossing.scav", p, l, spaces, nullptr);
    REQUIRE(l.r.placed.size() == 1);
    CHECK(l.unplaced == 0);
    scav_rect const at{ l.r.placed[0] };

    CommonAncestor const lca{ l.g.trans_common[t] };
    REQUIRE(lca.frame == l.c.root_submachine);
    CHECK(contains(l.z.sub[lca.frame.v], at));
    for (uint32_t const st : live_of(l.c)) {
      CAPTURE(st);
      CHECK_FALSE(overlaps(at, l.z.state[st]));
    }
    // A leg is the root's where its midpoint lies inside neither composite.
    scav_span const route{ l.r.route[t] };
    REQUIRE(route.len >= 2);
    Wide held_gap{ -1 };
    Wide inner_gap{ -1 };
    for (uint32_t k = 0; (k + 1) < route.len; ++k) {
      scav_point const a{ l.r.points[route.off + k] };
      scav_point const b{ l.r.points[route.off + k + 1] };
      scav_point const mid{ .x = a.x + floor_div(b.x - a.x, 2),
                            .y = a.y + floor_div(b.y - a.y, 2) };
      bool held{ true };
      for (StateId const side : lca.child) {
        if ((side.v != INVALID) && inside(mid, l.z.state[side.v])) { held = false; }
      }
      Wide const gap{ chebyshev_gap(at, span_rect(a, b)) };
      Wide &into{ held ? held_gap : inner_gap };
      into = (into < 0) ? gap : imin(into, gap);
    }
    REQUIRE(held_gap >= 0);
    REQUIRE(inner_gap >= 0);  // the piece inside `Right`
    CHECK(held_gap <= label_leader(p));
    CHECK(held_gap < inner_gap);
  }
}

TEST_CASE("gauntlet: a long edge's label widens no boundary another already widened") {
  // Both labels clear every state and each other; row 0 unsearched, which keeps the
  // chain's own ranks, is also held to the gap widths.
  for (scav_profile const &p :
       { readable(), compact(), one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    CAPTURE(p.portfolio_k);
    Laid bare;
    lay("long.scav", p, bare);
    std::array<uint32_t, 2> labelled{ INVALID, INVALID };
    uint32_t found{ 0 };
    for (uint32_t k = 0; (k < bare.c.transitions.size()) && (found < 2); ++k) {
      if (bare.c.transitions[k].label.len != 0) { labelled[found++] = k; }
    }
    REQUIRE(found == 2);
    int32_t const wide{ 3000 };
    int32_t const along{ 1500 };
    std::array<scav_path_box, 2> const boxes{
      scav_path_box{ .subject = labelled[0], .w = wide, .h = 269, .order = 0 },
      scav_path_box{ .subject = labelled[1], .w = along, .h = 269, .order = 0 },
    };
    scav_spaces const spaces{ .path_box = boxes.data(), .n_path_box = 2 };
    Laid l;
    lay("long.scav", p, l, spaces, nullptr);
    CHECK(l.unplaced == 0);
    REQUIRE(l.r.placed.size() == 2);
    for (scav_rect const &at : l.r.placed) {
      for (uint32_t const st : live_of(l.c)) {
        CAPTURE(st);
        CHECK_FALSE(overlaps(at, l.z.state[st]));
      }
    }
    CHECK_FALSE(overlaps(l.r.placed[0], l.r.placed[1]));
    if (p.portfolio_k != 0) { continue; }

    Transition const &first{ l.c.transitions[labelled[0]] };
    Transition const &across{ l.c.transitions[labelled[1]] };
    REQUIRE(first.src == across.src);
    uint32_t const from{ l.o.nodes[l.o.state_node[across.src.v]].rank };
    uint32_t const to{ l.o.nodes[l.o.state_node[across.dst.v]].rank };
    REQUIRE(l.o.nodes[l.o.state_node[first.dst.v]].rank == (from + 1));
    REQUIRE(to == (from + 3));
    Span const gaps{ l.o.sub_gaps[l.c.root_submachine.v] };
    REQUIRE(gaps.len >= to);
    CHECK(l.o.gaps[gaps.off + from] >= wide);
    for (uint32_t b = from + 1; b < to; ++b) {
      CAPTURE(b);
      CHECK(l.o.gaps[gaps.off + b] < along);
    }
  }
}

TEST_CASE("gauntlet: a chain of states turns only where the fold cuts it") {
  // Four boxes in a row fold into two rows; two of the edges step between rows.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("chain.scav", p, l);
    CHECK(l.lane_moves == 0);
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      CAPTURE(t);
      // An edge across the cut turns twice at most.
      CHECK(l.r.route[t].len <= 4);
    }
  }
}

TEST_CASE("gauntlet: a folded frame's second piece starts under the state entering it") {
  // `First -> Second` crosses the cut. Row 0 unsearched takes the scale
  // measure's fold.
  for (scav_profile const &p : { one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    Laid bare;
    lay("folded.scav", p, bare);
    uint32_t const first{ state_named(bare.c, "First") };
    uint32_t const second{ state_named(bare.c, "Second") };
    uint32_t const box{ state_named(bare.c, "Box") };
    REQUIRE(first != INVALID);
    REQUIRE(second != INVALID);
    REQUIRE(box != INVALID);
    uint32_t t{ INVALID };
    for (uint32_t k = 0; k < bare.c.transitions.size(); ++k) {
      if ((bare.c.transitions[k].src.v == first) &&
          (bare.c.transitions[k].dst.v == second)) {
        t = k;
      }
    }
    REQUIRE(t != INVALID);
    // A real-text title band on every normal state folds the run.
    std::vector<scav_box_space> titles(bare.c.states.size(), scav_box_space{});
    for (uint32_t st = 0; st < titles.size(); ++st) {
      if (bare.c.states[st].kind == StateKind::Normal) {
        titles[st] = { .min_w = 832, .h_before = 397, .h_after = 0 };
      }
    }
    scav_path_box const label{ .subject = t, .w = 1856, .h = 269, .order = 0 };
    scav_spaces const spaces{ .box_state = titles.data(),
                              .n_box_state = static_cast<uint32_t>(titles.size()),
                              .path_box = &label,
                              .n_path_box = 1 };
    Laid l;
    lay("folded.scav", p, l, spaces, nullptr);
    scav_rect const &above{ l.z.state[first] };
    scav_rect const &below{ l.z.state[second] };
    REQUIRE(below.y >= (above.y + above.h));
    CHECK(below.x == above.x);

    // One straight leg down, one arc in from both leading corners.
    scav_span const route{ l.r.route[t] };
    REQUIRE(route.len == 2);
    scav_point const from{ l.r.points[route.off] };
    scav_point const to{ l.r.points[route.off + 1] };
    CHECK(from.x == to.x);
    int32_t const arc{ imax(imax(state_corner_radius(StateKind::Normal, above, p.pad),
                                 state_corner_radius(StateKind::Normal, below, p.pad)),
                            1) };
    CHECK(from.x == (below.x + arc));

    // The label sits in the room sizing reserved, on the leg's trailing side.
    REQUIRE(l.r.placed.size() == 1);
    CHECK(l.unplaced == 0);
    scav_rect const at{ l.r.placed[0] };
    CHECK(at.x >= from.x);
    uint32_t const frame{ l.c.submachine_ids[l.c.states[box].submachines.off].v };
    CHECK(contains(l.z.sub[frame], at));
  }
}

TEST_CASE(
    "gauntlet: a run the scale measure folds is laid straight where that is smaller") {
  // Row 0 folds `watch` and breaks its run; the culled search lays `Fine`, `Late` and
  // `Lost` on one line, joined by straight legs, in a smaller chart.
  auto const straight = [](Laid const &l) {  // the run centred on one line, legs straight
    std::array<uint32_t, 3> const run{ state_named(l.c, "Fine"),
                                       state_named(l.c, "Late"),
                                       state_named(l.c, "Lost") };
    std::array<Wide, 3> cx{};
    std::array<Wide, 3> cy{};
    for (uint32_t k = 0; k < run.size(); ++k) {
      REQUIRE(run[k] != INVALID);
      scav_rect const b{ l.z.state[run[k]] };
      cx[k] = Wide{ b.x } + (b.w / 2);
      cy[k] = Wide{ b.y } + (b.h / 2);
    }
    bool legs{ true };
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      Transition const &tr{ l.c.transitions[t] };
      if (((tr.src.v == run[0]) && (tr.dst.v == run[1])) ||
          ((tr.src.v == run[1]) && (tr.dst.v == run[2]))) {
        legs = legs && (l.r.route[t].len == 2);
      }
    }
    bool const across{ (cy[0] == cy[1]) && (cy[1] == cy[2]) };
    bool const down{ (cx[0] == cx[1]) && (cx[1] == cx[2]) };
    return legs && (across || down);
  };
  for (scav_profile p : { readable() }) {
    CAPTURE(p.profile_id);
    REQUIRE(profile_search("culled", p));
    Laid bare;
    lay("unfolded.scav", one_row(p), bare);
    uint32_t const busy{ state_named(bare.c, "Busy") };
    REQUIRE(busy != INVALID);
    REQUIRE(bare.c.states[busy].submachines.len == 2);
    uint32_t const watch{
      bare.c.submachine_ids[bare.c.states[busy].submachines.off + 1].v
    };
    REQUIRE(bare.z.folded[watch] != 0);
    REQUIRE_FALSE(straight(bare));

    Laid l;
    lay("unfolded.scav", p, l);
    CHECK(straight(l));
    CHECK((Wide{ l.z.chart.w } * l.z.chart.h) < (Wide{ bare.z.chart.w } * bare.z.chart.h));
  }
}

TEST_CASE("gauntlet: a turn that pays once the root re-ranks around it is reached") {
  // `kicked` at row 1 with `outbound` turned down, the root re-ranked and its exit
  // re-faced: a kick searched in its own frame alone stops dearer, and a search that
  // kicks outward costs no more than this drawing. Both hold `inbound`'s start dot across.
  scav_profile p{ readable() };
  REQUIRE(profile_search("culled", p));
  SearchPins held;
  uint32_t row{ INVALID };
  REQUIRE(scav::test::corpus_pins_read("--end 0:0:1:2", row, held));
  SearchPins known;
  REQUIRE(scav::test::corpus_pins_read(
      "--portfolio-row 1 --rank 0:3 --rank 4:2 --rank 1:1 --cut 7:1 --end 7:0:1:1 "
      "--end 7:1:1:3 --end 0:0:1:2 --orient 2",
      row,
      known));
  REQUIRE(row == 1);
  scav_profile pinned_row{ one_row(p) };
  pinned_row.trybox ^= 1;  // row 1's tuple as row 0 of a table of one
  Laid pinned;
  lay("kicked.scav", pinned_row, pinned, {}, &known);
  Cost const want{ cost_of(cost_columns(pinned.c, pinned.g, p), p) };
  REQUIRE(want.t0_violations == 0);

  Laid searched;
  lay("kicked.scav", p, searched, {}, &held);
  Cost const got{ cost_of(cost_columns(searched.c, searched.g, p), p) };
  CAPTURE(want.t2);
  CAPTURE(got.t2);
  CHECK_FALSE(cost_less(want, got));
}

TEST_CASE("gauntlet: a port level with a child keeps its seat, and the initial's moves") {
  // Row 0 unsearched seats the port and the initial's dot level with `First`,
  // both projecting onto one point of its leading face.
  for (scav_profile const &p : { one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("ported.scav", p, l);
    uint32_t const first{ state_named(l.c, "First") };
    uint32_t const above{ state_named(l.c, "Above") };
    REQUIRE(first != INVALID);
    REQUIRE(above != INVALID);
    uint32_t dot{ INVALID };
    uint32_t ported{ INVALID };
    std::vector<uint32_t> into;
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      Transition const &tr{ l.c.transitions[t] };
      if (tr.dst.v != first) { continue; }
      into.push_back(t);
      if (l.c.states[tr.src.v].kind == StateKind::Initial) { dot = t; }
      if (tr.src.v == above) { ported = t; }
    }
    REQUIRE(into.size() == 3);
    REQUIRE(dot != INVALID);
    REQUIRE(ported != INVALID);
    auto const last = [&](uint32_t t) {
      scav_span const route{ l.r.route[t] };
      REQUIRE(route.len >= 2);
      return l.r.points[route.off + route.len - 1];
    };
    REQUIRE(l.r.port[ported].len == 1);
    scav_port_slot const &slot{ l.r.slots[l.r.port[ported].off] };
    CHECK(last(ported).y == slot.y);
    for (uint32_t const t : into) {
      if (t == ported) { continue; }
      CAPTURE(t);
      CHECK_FALSE(same(last(t), last(ported)));
    }
  }
}

TEST_CASE(
    "gauntlet: a composite is entered by one straight line from where it is entered") {
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("above.scav", p, l);
    uint32_t const source{ state_named(l.c, "Source") };
    uint32_t const middle{ state_named(l.c, "Middle") };
    REQUIRE(source != INVALID);
    REQUIRE(middle != INVALID);
    uint32_t drop{ INVALID };
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      if (l.c.transitions[t].src.v == source) { drop = t; }
    }
    REQUIRE(drop != INVALID);
    scav_span const route{ l.r.route[drop] };
    REQUIRE(route.len >= 2);
    scav_point const first{ l.r.points[route.off] };
    scav_point const last{ l.r.points[route.off + route.len - 1] };
    bool const vertical{ first.x == last.x };
    for (uint32_t k = 0; k < route.len; ++k) {
      scav_point const at{ l.r.points[route.off + k] };
      CAPTURE(k);
      CHECK((vertical ? (at.x == first.x) : (at.y == first.y)));
    }
    CHECK(on_border(first, l.z.state[source]));
    CHECK(on_border(last, l.z.state[middle]));
  }
}

TEST_CASE(
    "gauntlet: entered from directly above, a composite running across is entered on "
    "top") {
  // The root turned to run down puts `Source` over `Box`, whose frame runs across;
  // unsearched, the facing pass puts the port on the top border.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    SearchPins const seed{ .orients = { { .frame = SubmachineId{ 0 } } } };
    Laid l;
    lay("above.scav", one_row(p), l, {}, &seed);
    uint32_t const source{ state_named(l.c, "Source") };
    uint32_t const middle{ state_named(l.c, "Middle") };
    REQUIRE(source != INVALID);
    REQUIRE(middle != INVALID);
    REQUIRE(l.o.sub_down[0] == 1);
    REQUIRE(l.o.sub_down[l.c.states[middle].parent.v] == 0);
    uint32_t drop{ INVALID };
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      if (l.c.transitions[t].src.v == source) { drop = t; }
    }
    REQUIRE(drop != INVALID);
    REQUIRE(l.turned.ends.size() == 1);
    CHECK(l.turned.ends[0].trans.v == drop);
    CHECK(l.turned.ends[0].leg == 1);
    CHECK(l.turned.ends[0].end == 0);
    CHECK(l.turned.ends[0].face == 2);
    REQUIRE(l.r.port[drop].len == 1);
    CHECK(l.r.slots[l.r.port[drop].off].side == 2);

    scav_span const route{ l.r.route[drop] };
    REQUIRE(route.len >= 2);
    scav_rect const from{ l.z.state[source] };
    scav_rect const to{ l.z.state[middle] };
    scav_point const first{ l.r.points[route.off] };
    scav_point const last{ l.r.points[route.off + route.len - 1] };
    CHECK(first.y == (from.y + from.h));
    CHECK(last.y == to.y);
    for (uint32_t k = 0; k < route.len; ++k) {
      CAPTURE(k);
      CHECK(l.r.points[route.off + k].x == first.x);
    }
  }
}

TEST_CASE("gauntlet: a route through two nested borders crosses both at one height") {
  // Both frames run down and both ports sit on a left border, a cross border
  // whose port is placed along its frame's ranks. Unsearched.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid bare;
    lay("through.scav", one_row(p), bare);
    uint32_t const source{ state_named(bare.c, "Source") };
    uint32_t const outer{ state_named(bare.c, "Outer") };
    uint32_t const inner{ state_named(bare.c, "Inner") };
    uint32_t const target{ state_named(bare.c, "Target") };
    REQUIRE(source != INVALID);
    REQUIRE(outer != INVALID);
    REQUIRE(inner != INVALID);
    REQUIRE(target != INVALID);
    uint32_t reach{ INVALID };
    for (uint32_t t = 0; t < bare.c.transitions.size(); ++t) {
      if (bare.c.transitions[t].src.v == source) { reach = t; }
    }
    REQUIRE(reach != INVALID);
    auto const frame_of = [&](uint32_t st) {
      return bare.c.submachine_ids[bare.c.states[st].submachines.off];
    };
    SearchPins const seed{
      .ends = { { .trans = TransId{ reach }, .leg = 1, .end = 0, .face = 0 },
                { .trans = TransId{ reach }, .leg = 2, .end = 0, .face = 0 } },
      .orients = { { .frame = frame_of(outer) }, { .frame = frame_of(inner) } }
    };
    Laid l;
    lay("through.scav", one_row(p), l, {}, &seed);
    REQUIRE(l.o.sub_down[frame_of(outer).v] == 1);
    REQUIRE(l.o.sub_down[frame_of(inner).v] == 1);
    REQUIRE(l.r.port[reach].len == 2);
    for (uint32_t k = 0; k < 2; ++k) {
      CAPTURE(k);
      CHECK(l.r.slots[l.r.port[reach].off + k].side == 0);
    }
    scav_rect const in{ l.z.state[inner] };
    scav_rect const to{ l.z.state[target] };
    REQUIRE((to.y + (to.h / 2)) != (in.y + (in.h / 2)));

    scav_span const route{ l.r.route[reach] };
    REQUIRE(route.len >= 2);
    scav_point const first{ l.r.points[route.off] };
    scav_point const last{ l.r.points[route.off + route.len - 1] };
    for (uint32_t k = 0; k < route.len; ++k) {
      CAPTURE(k);
      CHECK(l.r.points[route.off + k].y == first.y);
    }
    CHECK(on_border(first, l.z.state[source]));
    CHECK(on_border(last, to));
  }
}

namespace {

// Pins for `carried.scav`: leg 1 of the entering route `enter` unchained, and `Box`'s run
// folded before `Third` only.
SearchPins carried_pins(Laid const &bare, uint32_t &enter) {
  uint32_t const left{ state_named(bare.c, "Left") };
  uint32_t const third{ state_named(bare.c, "Third") };
  REQUIRE(left != INVALID);
  REQUIRE(third != INVALID);
  enter = INVALID;
  for (uint32_t t = 0; t < bare.c.transitions.size(); ++t) {
    if ((bare.c.transitions[t].src.v == left) && (bare.c.transitions[t].dst.v == third)) {
      enter = t;
    }
  }
  REQUIRE(enter != INVALID);
  SearchPins pins{ .cuts = { { .trans = TransId{ enter }, .leg = 1 } } };
  SubmachineOrders const o{ order_submachines(bare.c, bare.g, {}, readable(), 0, pins) };
  uint32_t const frame{ bare.c.states[third].parent.v };
  pins.folds.push_back({ .frame = SubmachineId{ frame },
                         .mode = FOLD_ALWAYS,
                         .layer = o.nodes[o.state_node[third]].rank });
  return pins;
}

}  // namespace

TEST_CASE("gauntlet: a pinned cut before an entered state takes the port into its piece") {
  for (scav_profile const &p : { one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    Laid bare;
    lay("carried.scav", p, bare);
    uint32_t enter{ INVALID };
    SearchPins const pins{ carried_pins(bare, enter) };
    Laid l;
    lay("carried.scav", p, l, {}, &pins);
    uint32_t const first{ state_named(l.c, "First") };
    uint32_t const third{ state_named(l.c, "Third") };
    uint32_t const left{ state_named(l.c, "Left") };
    uint32_t const frame{ l.c.states[third].parent.v };
    REQUIRE(l.z.folded[frame] != 0);
    scav_rect const &top{ l.z.state[first] };
    scav_rect const &target{ l.z.state[third] };
    CHECK(target.y >= (top.y + top.h));  // in the second piece
    CHECK(target.x <= top.x);            // no further in than the frame's first state

    // Straight, and at most the gap between the two states plus a rank gap long.
    scav_span const route{ l.r.route[enter] };
    REQUIRE(route.len >= 2);
    Wide len{ 0 };
    for (uint32_t k = 1; k < route.len; ++k) {
      scav_point const a{ l.r.points[route.off + k - 1] };
      scav_point const b{ l.r.points[route.off + k] };
      CHECK(a.y == b.y);
      len += imax(Wide{ b.x } - a.x, Wide{ a.x } - b.x) +
             imax(Wide{ b.y } - a.y, Wide{ a.y } - b.y);
    }
    scav_rect const &source{ l.z.state[left] };
    CHECK(len <= ((Wide{ target.x } - (source.x + source.w)) + p.rank_sep));
  }
}

TEST_CASE("gauntlet: a cut before a boundary-fed state is taken, and carries the port") {
  Laid bare;
  lay("carried.scav", one_row(readable()), bare);
  uint32_t enter{ INVALID };
  SearchPins const pins{ carried_pins(bare, enter) };
  uint32_t const layer{ pins.folds[0].layer };
  scav_layout_opts o{ .profile = one_row(readable()), .router = 0, .threads = 1 };
  std::vector<scav_placed> placed;
  std::vector<Diagnostic> diags;
  TraceRecord t;
  trace_sink_set(&t);
  bool const ran{
    layout_run(bare.c, {}, o, placed, diags, nullptr, nullptr, 0, nullptr, nullptr, &pins)
  };
  trace_sink_set(nullptr);
  REQUIRE(ran);
  uint32_t taken{ 0 };
  uint32_t refused{ 0 };
  uint32_t carried{ 0 };
  for (TraceEvent const &e : t.events()) {
    if (e.frame != pins.folds[0].frame.v) { continue; }
    if (e.kind == TraceKind::FoldCut) { ++((e.fold.refused != 0) ? refused : taken); }
    if ((e.kind == TraceKind::BoundaryCarried) && (e.carry.rank == layer)) { ++carried; }
  }
  CHECK(taken == 1);
  CHECK(refused == 0);
  CHECK(carried == 1);
}

TEST_CASE("gauntlet: a composite entered straight holds its first state a clearance in") {
  for (scav_profile const &p :
       { readable(), compact(), one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    CAPTURE(p.portfolio_m);
    Laid l;
    lay("entered.scav", p, l);
    uint32_t const outside{ state_named(l.c, "Outside") };
    uint32_t const box{ state_named(l.c, "Box") };
    uint32_t const first{ state_named(l.c, "First") };
    REQUIRE(outside != INVALID);
    REQUIRE(box != INVALID);
    REQUIRE(first != INVALID);
    scav_rect const outer{ l.z.state[box] };
    scav_rect const band{ l.z.before[box] };
    scav_rect const in{ l.z.state[first] };

    uint32_t t{ INVALID };
    for (uint32_t k = 0; k < l.c.transitions.size(); ++k) {
      Transition const &tr{ l.c.transitions[k] };
      if ((tr.src.v == outside) && (tr.dst.v == first)) { t = k; }
    }
    REQUIRE(t != INVALID);
    scav_span const route{ l.r.route[t] };
    REQUIRE(route.len >= 2);
    scav_point const from{ l.r.points[route.off] };
    bool across{ true };
    bool down{ true };
    for (uint32_t k = 1; k < route.len; ++k) {
      across = across && (l.r.points[route.off + k].y == from.y);
      down = down && (l.r.points[route.off + k].x == from.x);
    }
    CHECK((across || down));

    Wide gap{ 0 };  // from the inside of the crossed border to `First`
    if (from.x < outer.x) {
      gap = Wide{ in.x } - (outer.x + p.pad);
    } else if (from.x >= (outer.x + outer.w)) {
      gap = (Wide{ outer.x } + outer.w - p.pad) - (Wide{ in.x } + in.w);
    } else if (from.y < outer.y) {
      gap = Wide{ in.y } - (Wide{ band.y } + band.h);
    } else {
      gap = (Wide{ outer.y } + outer.h - p.pad) - (Wide{ in.y } + in.h);
    }
    CHECK(gap >= 0);
    CHECK(gap <= box_clearance(p));
  }
}

namespace {

// Checks that the transition leaving `from` runs straight from its border to `to`'s.
void straight_from(Laid const &l, uint32_t from, uint32_t to) {
  uint32_t t{ INVALID };
  for (uint32_t k = 0; k < l.c.transitions.size(); ++k) {
    if (l.c.transitions[k].src.v == from) { t = k; }
  }
  REQUIRE(t != INVALID);
  scav_span const route{ l.r.route[t] };
  REQUIRE(route.len >= 2);
  scav_point const first{ l.r.points[route.off] };
  scav_point const last{ l.r.points[route.off + route.len - 1] };
  bool across{ true };
  bool down{ true };
  for (uint32_t k = 1; k < route.len; ++k) {
    across = across && (l.r.points[route.off + k].y == first.y);
    down = down && (l.r.points[route.off + k].x == first.x);
  }
  CHECK((across || down));
  CHECK(on_border(first, l.z.state[from]));
  CHECK(on_border(last, l.z.state[to]));
}

}  // namespace

TEST_CASE("gauntlet: a port on a rank border sits level with the state it joins") {
  // `Source -> Box/Target` crosses `Box`'s leading border into its second rank
  // through a bend beside `First`; the port and the bend sit level with `Target`'s face.
  for (scav_profile const &p :
       { readable(), compact(), one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    CAPTURE(p.portfolio_m);
    Laid l;
    lay("level.scav", p, l);
    uint32_t const source{ state_named(l.c, "Source") };
    uint32_t const target{ state_named(l.c, "Target") };
    REQUIRE(source != INVALID);
    REQUIRE(target != INVALID);
    straight_from(l, source, target);
  }
}

TEST_CASE("gauntlet: a state beside a composite is centred on the port it enters") {
  // `Source`, ranked with `Box`, joins `Box/Target` through a port on `Box`'s
  // bottom border that sits level with `Target`, off `Box`'s centre.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid bare;
    lay("under.scav", one_row(p), bare);
    uint32_t const source{ state_named(bare.c, "Source") };
    uint32_t const box{ state_named(bare.c, "Box") };
    uint32_t const target{ state_named(bare.c, "Target") };
    REQUIRE(source != INVALID);
    REQUIRE(box != INVALID);
    REQUIRE(target != INVALID);
    uint32_t const rank{ bare.o.nodes[bare.o.state_node[box]].rank };
    SearchPins const seed{ .ranks = { { .state = StateId{ source }, .rank = rank } } };
    Laid l;
    lay("under.scav", one_row(p), l, {}, &seed);
    REQUIRE(l.o.nodes[l.o.state_node[source]].rank == l.o.nodes[l.o.state_node[box]].rank);
    scav_rect const from{ l.z.state[source] };
    scav_rect const to{ l.z.state[target] };
    scav_rect const around{ l.z.state[box] };
    REQUIRE(from.y >= (around.y + around.h));
    REQUIRE((to.x + (to.w / 2)) != (around.x + (around.w / 2)));
    straight_from(l, source, target);
  }
}

TEST_CASE("gauntlet: every state lies inside the frame it is drawn in" *
          doctest::test_suite("full")) {
  for (char const *name : GAUNTLET) {
    for (scav_profile const &p :
         { readable(), compact(), one_row(readable()), one_row(compact()) }) {
      CAPTURE(name);
      CAPTURE(p.profile_id);
      CAPTURE(p.portfolio_m);
      Laid l;
      lay(name, p, l);
      for (uint32_t const st : live_of(l.c)) {
        CAPTURE(chart_string(l.c, l.c.states[st].name));
        CHECK(contains(l.z.sub[l.c.states[st].parent.v], l.z.state[st]));
      }
    }
  }
}

TEST_CASE("gauntlet: a pseudostate seated in a layer leaves the layers before it alone") {
  // `* -> T` seats beside `T`; `B` is at most a rank gap past `A`, however wide `T` is.
  for (scav_profile const &p : { one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("pulled.scav", p, l);
    uint32_t const a{ state_named(l.c, "A") };
    uint32_t const b{ state_named(l.c, "B") };
    REQUIRE(a != INVALID);
    REQUIRE(b != INVALID);
    scav_rect const from{ l.z.state[a] };
    scav_rect const to{ l.z.state[b] };
    CHECK(to.x <= (from.x + from.w + p.rank_sep));
  }
}

TEST_CASE("gauntlet: a run's arrows each span one gap, not the drawing") {
  // Each route is at most the widest state plus `rank_sep` long.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("stretch.scav", p, l);
    int32_t widest{ 0 };
    for (uint32_t const st : live_of(l.c)) { widest = imax(widest, l.z.state[st].w); }
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      scav_span const rt{ l.r.route[t] };
      Wide length{ 0 };
      for (uint32_t k = 0; (k + 1) < rt.len; ++k) {
        scav_point const a{ l.r.points[rt.off + k] };
        scav_point const b{ l.r.points[rt.off + k + 1] };
        length +=
            Wide{ imax(a.x, b.x) - imin(a.x, b.x) } + (imax(a.y, b.y) - imin(a.y, b.y));
      }
      CAPTURE(t);
      CHECK(length <= (Wide{ widest } + p.rank_sep));
    }
  }
}

TEST_CASE("gauntlet: a route passing through a composite bends outside it" *
          doctest::test_suite("full")) {
  // A bend strictly inside `Arm` and outside `Moving` is in a state the route
  // only passes through; the leg across `Arm` is straight at either weight.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    for (int32_t const weight : { 0, p.w_transit_bends }) {
      CAPTURE(weight);
      scav_profile priced{ p };
      priced.w_transit_bends = weight;
      Laid l;
      lay("transit.scav", priced, l);
      uint32_t const gripping{ state_named(l.c, "Gripping") };
      uint32_t const arm{ state_named(l.c, "Arm") };
      uint32_t const moving{ state_named(l.c, "Moving") };
      REQUIRE(gripping != INVALID);
      REQUIRE(arm != INVALID);
      REQUIRE(moving != INVALID);
      uint32_t extend{ INVALID };
      for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
        if (l.c.transitions[t].src.v == gripping) { extend = t; }
      }
      REQUIRE(extend != INVALID);
      scav_span const route{ l.r.route[extend] };
      REQUIRE(route.len >= 2);
      uint32_t in_arm{ 0 };
      for (uint32_t k = 1; (k + 1) < route.len; ++k) {
        scav_point const a{ l.r.points[route.off + k - 1] };
        scav_point const b{ l.r.points[route.off + k] };
        scav_point const c{ l.r.points[route.off + k + 1] };
        bool const straight{ ((a.x == b.x) && (b.x == c.x)) ||
                             ((a.y == b.y) && (b.y == c.y)) };
        if (!straight && strictly_inside(b, l.z.state[arm]) &&
            !strictly_inside(b, l.z.state[moving])) {
          ++in_arm;
        }
      }
      CHECK(in_arm == 0U);
    }
  }
}

TEST_CASE("gauntlet: priced whitespace takes the composite drawn tighter") {
  // Box's chain runs loose or tight; priced at 16 per em², the search keeps the drawing
  // that leaves less of Box empty, and neither drawing bends or crosses.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    std::array<int64_t, 2> empty{};
    for (int32_t const weight : { 0, 16 }) {
      CAPTURE(weight);
      scav_profile priced{ p };
      priced.w_whitespace = weight;
      Laid l;
      lay("tight.scav", priced, l);
      CostTerms const t{ cost_terms(l.c, l.g, l.z, l.r, {}, priced) };
      CHECK(t.bends == 0);
      CHECK(t.crossings == 0);
      empty[(weight == 0) ? 0U : 1U] = t.whitespace;
    }
    CHECK(empty[1] < empty[0]);
  }
}

TEST_CASE("gauntlet: a route leaving a composite turns one corner into its target") {
  // Each route out of Box onto Fault leaves along its port's lead and turns at most once,
  // onto the leg that enters Fault square to its face, under the culled search.
  for (scav_profile p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    REQUIRE(profile_search("culled", p));
    Laid l;
    lay("corner.scav", p, l);
    uint32_t const fault{ state_named(l.c, "Fault") };
    REQUIRE(fault != INVALID);
    for (char const *name : { "First", "Second" }) {
      CAPTURE(name);
      uint32_t const from{ state_named(l.c, name) };
      REQUIRE(from != INVALID);
      uint32_t leaving{ INVALID };
      for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
        Transition const &tr{ l.c.transitions[t] };
        if ((tr.src.v == from) && (tr.dst.v == fault)) { leaving = t; }
      }
      REQUIRE(leaving != INVALID);
      scav_span const route{ l.r.route[leaving] };
      REQUIRE(route.len >= 2);
      uint32_t turns{ 0 };
      for (uint32_t k = 1; (k + 1) < route.len; ++k) {
        scav_point const a{ l.r.points[route.off + k - 1] };
        scav_point const b{ l.r.points[route.off + k] };
        scav_point const c{ l.r.points[route.off + k + 1] };
        bool const straight{ ((a.x == b.x) && (b.x == c.x)) ||
                             ((a.y == b.y) && (b.y == c.y)) };
        turns += straight ? 0U : 1U;
      }
      CHECK(turns <= 1U);
      if (turns == 0U) { continue; }
      scav_point const last{ l.r.points[route.off + route.len - 1] };
      scav_point const before{ l.r.points[route.off + route.len - 2] };
      scav_rect const box{ l.z.state[fault] };
      if (before.x == last.x) {
        CHECK(((last.y == box.y) || (last.y == (box.y + box.h))));
      } else {
        CHECK(before.y == last.y);
        CHECK(((last.x == box.x) || (last.x == (box.x + box.w))));
      }
    }
  }
}

namespace {

// Gauntlet chart `name`, loaded only; tests index space requests by its states.
Chart loaded(char const *name) {
  std::string path{ SCAV_TEST_DATA_DIR "/charts/gauntlet/" };
  path += name;
  Loader loader;
  std::vector<Diagnostic> diags;
  std::string failed;
  Chart c;
  REQUIRE(load_file(path.c_str(), loader, c, diags, failed));
  return c;
}

scav_spaces spaces_of(std::vector<scav_box_space> const &box) {
  return { .box_state = box.data(),
           .n_box_state = static_cast<uint32_t>(box.size()),
           .box_state_stride = static_cast<uint32_t>(sizeof(scav_box_space)) };
}

// Whether any segment of any route enters any nonempty wall of any state: its sealed
// bands, and its loop room for every route but its own inner loops.
bool any_band_entered(Laid const &l) {
  for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
    scav_span const route{ l.r.route[t] };
    bool const loop{ inner_loop(l.c, t) };
    for (uint32_t k = 0; (k + 1) < route.len; ++k) {
      scav_point const a{ l.r.points[route.off + k] };
      scav_point const b{ l.r.points[route.off + k + 1] };
      for (uint32_t st = 0; st < l.c.states.size(); ++st) {
        std::array<scav_rect, 5> const walls{ state_walls(l.z, st) };
        bool const own{ loop && (l.c.transitions[t].src.v == st) };
        for (uint32_t w = 0; w < (own ? 4U : 5U); ++w) {
          scav_rect const &wall{ walls[w] };
          if ((wall.w > 0) && (wall.h > 0) && enters(a, b, wall)) { return true; }
        }
      }
    }
  }
  return false;
}

// State `st`'s interior inside its ring, less its four bands.
scav_rect free_interior(SizedLayout const &z, uint32_t st) {
  int32_t const x0{ z.lead[st].x + z.lead[st].w };
  int32_t const y0{ z.before[st].y + z.before[st].h };
  return { .x = x0, .y = y0, .w = z.trail[st].x - x0, .h = z.after[st].y - y0 };
}

// Inner loop `t`: both ends on its room's exit face of the free interior (the border where
// no band lines that side, the band's inner edge where one does), its far leg inside the
// free interior, its room in the placement's corner `sep` off each band, and no band of
// its state entered.
void loop_lands(Laid const &l, uint32_t t, int32_t sep) {
  uint32_t const st{ l.c.transitions[t].src.v };
  LoopPlace const at{ loop_place(l.z, st) };
  CAPTURE(at.face);
  CAPTURE(at.end);
  scav_rect const &box{ l.z.state[st] };
  std::array<scav_rect, 4> const band{ l.z.lead[st],
                                       l.z.trail[st],
                                       l.z.before[st],
                                       l.z.after[st] };
  std::array<int32_t, 4> const border{ box.x, box.x + box.w, box.y, box.y + box.h };
  std::array<int32_t, 4> const inner{ band[0].x + band[0].w,
                                      band[1].x,
                                      band[2].y + band[2].h,
                                      band[3].y };
  bool const vertical{ at.face >= 2 };
  bool const lined{ vertical ? (band[at.face].h > 0) : (band[at.face].w > 0) };
  int32_t const edge{ lined ? inner[at.face] : border[at.face] };
  scav_span const route{ l.r.route[t] };
  REQUIRE(route.len == 4);
  scav_point const *const pt{ l.r.points.data() + route.off };
  CHECK((vertical ? pt[0].y : pt[0].x) == edge);
  CHECK((vertical ? pt[3].y : pt[3].x) == edge);
  CHECK((vertical ? (pt[0].x < pt[3].x) : (pt[0].y < pt[3].y)));
  scav_rect const hole{ free_interior(l.z, st) };
  for (uint32_t k = 1; k < 3; ++k) { CHECK(strictly_inside(pt[k], hole)); }
  scav_rect const &room{ l.z.loop[st] };
  bool const low_x{ (at.face == 0) || (vertical && (at.end == 0)) };
  bool const low_y{ (at.face == 2) || (!vertical && (at.end == 0)) };
  auto const gap = [sep](int32_t extent) { return (extent > 0) ? sep : 0; };
  CHECK((low_x ? (room.x == (hole.x + gap(band[0].w)))
               : ((room.x + room.w) == ((hole.x + hole.w) - gap(band[1].w)))));
  CHECK((low_y ? (room.y == (hole.y + gap(band[2].h)))
               : ((room.y + room.h) == ((hole.y + hole.h) - gap(band[3].h)))));
  std::array<scav_rect, 5> const walls{ state_walls(l.z, st) };
  for (uint32_t k = 0; k < 3; ++k) {
    for (uint32_t w = 0; w < 4; ++w) {
      scav_rect const &wall{ walls[w] };
      if ((wall.w > 0) && (wall.h > 0)) { CHECK_FALSE(enters(pt[k], pt[k + 1], wall)); }
    }
  }
}

// One `w` by `h` box per labelled transition of `c`.
std::vector<scav_path_box> label_boxes(Chart const &c, int32_t w, int32_t h) {
  std::vector<scav_path_box> out;
  for (uint32_t t = 0; t < c.transitions.size(); ++t) {
    if (c.transitions[t].label.len != 0) {
      out.push_back({ .subject = t, .w = w, .h = h, .order = 0 });
    }
  }
  return out;
}

uint32_t from_named(Chart const &c, uint32_t src) {
  for (uint32_t t = 0; t < c.transitions.size(); ++t) {
    if (c.transitions[t].src.v == src) { return t; }
  }
  return INVALID;
}

}  // namespace

TEST_CASE("gauntlet: a header walls its face, so the port from above moves off it") {
  // `above` with its root turned to run down puts Source over Box; a header on Box's top
  // sends the port to another face.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Chart const probe{ loaded("above.scav") };
    uint32_t const box{ state_named(probe, "Box") };
    REQUIRE(box != INVALID);
    std::vector<scav_box_space> rows(probe.states.size());
    rows[box].h_before = 4 * p.font_size_grid;
    scav_spaces const s{ spaces_of(rows) };
    SearchPins const seed{ .orients = { { .frame = SubmachineId{ 0 } } } };
    Laid l;
    lay("above.scav", one_row(p), l, s, &seed);
    uint32_t const drop{ from_named(l.c, state_named(l.c, "Source")) };
    uint32_t const middle{ state_named(l.c, "Middle") };
    REQUIRE(drop != INVALID);
    REQUIRE(l.r.port[drop].len == 1);
    CHECK(l.r.slots[l.r.port[drop].off].side != 2);
    CHECK_FALSE(any_band_entered(l));
    CHECK(cost_terms(l.c, l.g, l.z, l.r, s, one_row(p)).through_band == 0);
    scav_span const route{ l.r.route[drop] };
    REQUIRE(route.len >= 2);
    CHECK(on_border(l.r.points[route.off + route.len - 1], l.z.state[middle]));
  }
}

TEST_CASE("gauntlet: a port takes the one face no band lines") {
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Chart const probe{ loaded("above.scav") };
    uint32_t const box{ state_named(probe, "Box") };
    REQUIRE(box != INVALID);
    std::vector<scav_box_space> rows(probe.states.size());
    rows[box] = { .min_w = 0,
                  .h_before = 2 * p.font_size_grid,
                  .h_after = 0,
                  .w_before = 2 * p.font_size_grid,
                  .w_after = 2 * p.font_size_grid };
    scav_spaces const s{ spaces_of(rows) };
    Laid l;
    lay("above.scav", one_row(p), l, s, nullptr);
    uint32_t const drop{ from_named(l.c, state_named(l.c, "Source")) };
    REQUIRE(drop != INVALID);
    REQUIRE(l.r.port[drop].len == 1);
    CHECK(l.r.slots[l.r.port[drop].off].side == 3);
    CHECK_FALSE(any_band_entered(l));
    CHECK(cost_terms(l.c, l.g, l.z, l.r, s, one_row(p)).through_band == 0);
  }
}

TEST_CASE("gauntlet: a route into a state walled on every face crosses its band square") {
  // `above` with a band on each of Box's faces: the drop stays orthogonal and pays Tier 0.
  scav_router_id id{};
  REQUIRE(router_by_name(reinterpret_cast<scav_byte const *>("orthogonal"), 10, id));
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Chart const probe{ loaded("above.scav") };
    uint32_t const box{ state_named(probe, "Box") };
    REQUIRE(box != INVALID);
    int32_t const band{ 2 * p.font_size_grid };
    std::vector<scav_box_space> rows(probe.states.size());
    rows[box] = { .min_w = 0,
                  .h_before = band,
                  .h_after = band,
                  .w_before = band,
                  .w_after = band };
    scav_spaces const s{ spaces_of(rows) };
    Laid l;
    lay("above.scav", one_row(p), l, s, nullptr);
    CHECK(l.r.degraded() == 0);
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      CAPTURE(t);
      scav_span const route{ l.r.route[t] };
      CHECK(route.len >= 2);
      for (uint32_t k = 0; (k + 1) < route.len; ++k) {
        scav_point const a{ l.r.points[route.off + k] };
        scav_point const b{ l.r.points[route.off + k + 1] };
        CHECK(((a.x == b.x) || (a.y == b.y)));
      }
    }
    CHECK(cost_terms(l.c, l.g, l.z, l.r, s, one_row(p)).through_band > 0);

    Chart c{ loaded("above.scav") };
    scav_layout_opts const o{ .profile = one_row(p), .router = id, .threads = 1 };
    std::vector<scav_placed> placed;
    std::vector<Diagnostic> diags;
    TraceRecord trace;
    trace_sink_set(&trace);
    bool const ran{ layout_run(c, s, o, placed, diags) };
    trace_sink_set(nullptr);
    REQUIRE(ran);
    CHECK(std::ranges::count_if(trace.events(), [](TraceEvent const &e) {
            return e.kind == TraceKind::RouteWalled;
          }) > 0);
  }
}

TEST_CASE("gauntlet: a state walled on every face is still drawn, and pays for the wall") {
  // Every face of every composite carries a band: layout succeeds, draws every transition,
  // and Tier 0 counts the band crossings.
  scav_router_id id{};
  REQUIRE(router_by_name(reinterpret_cast<scav_byte const *>("orthogonal"), 10, id));
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    for (char const *name : { "above.scav", "mixed.scav", "header.scav" }) {
      CAPTURE(name);
      Chart c{ loaded(name) };
      std::vector<scav_box_space> rows(c.states.size());
      for (uint32_t st = 0; st < c.states.size(); ++st) {
        if (c.states[st].submachines.len == 0) { continue; }
        rows[st] = { .min_w = 0,
                     .h_before = p.font_size_grid,
                     .h_after = p.font_size_grid,
                     .w_before = p.font_size_grid,
                     .w_after = p.font_size_grid };
      }
      scav_spaces const s{ spaces_of(rows) };
      std::vector<scav_placed> placed;
      std::vector<Diagnostic> diags;
      scav_layout_opts const o{ .profile = p, .router = id, .threads = 0 };
      REQUIRE(layout_run(c, s, o, placed, diags));
      ColumnId const routes{ column_find(c, "scav.geom.route") };
      REQUIRE(routes.v != INVALID);
      for (uint32_t t = 0; t < c.transitions.size(); ++t) {
        scav_span route{};
        std::memcpy(&route,
                    column_data(c, routes) + (size_t{ t } * sizeof(scav_span)),
                    sizeof(scav_span));
        CAPTURE(t);
        CHECK(route.len >= 2);
      }
      CHECK(cost_columns(c, decompose(c), p, s, placed).through_band > 0);
    }
  }
}

TEST_CASE("gauntlet: with every state headed, no route enters a band" *
          doctest::test_suite("full")) {
  ListedOnly const listed;
  for (char const *name : GAUNTLET) {
    for (scav_profile const &p : { readable(), compact() }) {
      std::string const chart{ name };
      CAPTURE(chart);
      CAPTURE(p.profile_id);
      Chart const probe{ loaded(name) };
      std::vector<scav_box_space> rows(probe.states.size());
      for (uint32_t st = 0; st < probe.states.size(); ++st) {
        if (probe.states[st].kind == StateKind::Normal) {
          rows[st].h_before = 2 * p.font_size_grid;
        }
      }
      scav_spaces const s{ spaces_of(rows) };
      Laid l;
      lay(name, p, l, s, nullptr);
      CHECK_FALSE(any_band_entered(l));
      CHECK(cost_terms(l.c, l.g, l.z, l.r, s, p).through_band == 0);
      for (scav_port_slot const &slot : l.r.slots) {
        CAPTURE(slot.x);
        CAPTURE(slot.y);
        bool headed_top{ false };  // on a headed state's top border; a region's is free
        for (uint32_t st = 0; st < l.c.states.size(); ++st) {
          scav_rect const r{ l.z.state[st] };
          headed_top =
              headed_top || ((rows[st].h_before > 0) && (slot.side == 2) &&
                             (slot.y == r.y) && (slot.x > r.x) && (slot.x < (r.x + r.w)));
        }
        CHECK_FALSE(headed_top);
      }
    }
  }
}

TEST_CASE("gauntlet: an internal loop stays inside its state, under its header") {
  // Each loop leaves its room's exit face and returns to it, every corner strictly inside
  // the free interior, clear of the header and the children, its label inside.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Chart const probe{ loaded("inloop.scav") };
    std::vector<scav_box_space> rows(probe.states.size());
    std::vector<scav_path_box> boxes;
    for (uint32_t st = 0; st < probe.states.size(); ++st) {
      if (probe.states[st].kind == StateKind::Normal) {
        rows[st].h_before = 2 * p.font_size_grid;
      }
    }
    for (uint32_t t = 0; t < probe.transitions.size(); ++t) {
      if (probe.transitions[t].label.len == 0) { continue; }
      boxes.push_back(
          { .subject = t, .w = 4 * p.font_size_grid, .h = p.font_size_grid, .order = 0 });
    }
    scav_spaces s{ spaces_of(rows) };
    s.path_box = boxes.data();
    s.n_path_box = static_cast<uint32_t>(boxes.size());
    s.path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box));
    Laid l;
    lay("inloop.scav", p, l, s, nullptr);
    uint32_t loops{ 0 };
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      Transition const &tr{ l.c.transitions[t] };
      if ((tr.src != tr.dst) || (tr.kind == TransKind::Default)) { continue; }
      CAPTURE(t);
      ++loops;
      loop_lands(l, t, p.sub_sep);
      scav_rect const hole{ free_interior(l.z, tr.src.v) };
      scav_span const route{ l.r.route[t] };
      scav_point const *const pt{ l.r.points.data() + route.off };
      for (uint32_t st = 0; st < l.c.states.size(); ++st) {
        if ((st == tr.src.v) || !ancestor(l.c, tr.src, { st })) { continue; }
        for (uint32_t k = 0; k < 3; ++k) {
          CHECK_FALSE(enters(pt[k], pt[k + 1], l.z.state[st]));
        }
      }
      for (uint32_t i = 0; i < boxes.size(); ++i) {
        if (boxes[i].subject != t) { continue; }
        scav_rect const &label{ l.r.placed[i] };
        CHECK(label.x >= hole.x);
        CHECK((label.x + label.w) <= (hole.x + hole.w));
        CHECK(label.y >= hole.y);
        CHECK((label.y + label.h) <= (hole.y + hole.h));
      }
    }
    CHECK(loops == 4);
    CHECK_FALSE(any_band_entered(l));
  }
}

TEST_CASE(
    "gauntlet: a pinned loop room lands its legs on its face's border or band edge") {
  // `room` with each of the eight placements pinned: unbanded, with all four bands, and
  // with all four bands ruled; a band's edge with no rule counts in Tier 0.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    for (uint32_t const mode : { 0U, 1U, 2U }) {
      CAPTURE(mode);
      bool const banded{ mode != 0 };
      Chart const probe{ loaded("room.scav") };
      uint32_t const idle{ state_named(probe, "Idle") };
      REQUIRE(idle != INVALID);
      std::vector<scav_box_space> rows(probe.states.size());
      if (banded) {
        rows[idle].w_before = 2 * p.font_size_grid;
        rows[idle].w_after = 2 * p.font_size_grid;
        rows[idle].h_before = 2 * p.font_size_grid;
        rows[idle].h_after = 2 * p.font_size_grid;
        rows[idle].ruled = (mode == 2) ? 0xFU : 0U;
      }
      std::vector<scav_path_box> const boxes{
        label_boxes(probe, 3 * p.font_size_grid, p.font_size_grid)
      };
      scav_spaces s{ spaces_of(rows) };
      s.path_box = boxes.data();
      s.n_path_box = static_cast<uint32_t>(boxes.size());
      s.path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box));
      for (uint32_t k = 0; k < 8; ++k) {
        CAPTURE(k);
        SearchPins const seed{
          .loops = { { .state = StateId{ idle }, .face = k / 2, .end = k % 2 } }
        };
        Laid l;
        lay("room.scav", one_row(p), l, s, &seed);
        REQUIRE(l.z.loop_place.size() > idle);
        CHECK(l.z.loop_place[idle] == k);
        scav_rect const &box{ l.z.state[idle] };
        std::array<int32_t, 4> const border{ box.x, box.x + box.w, box.y, box.y + box.h };
        CHECK((loop_boundary(l.z, idle, k / 2) != border[k / 2]) == banded);
        for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
          if (inner_loop(l.c, t)) { loop_lands(l, t, p.sub_sep); }
        }
        CHECK_FALSE(any_band_entered(l));
        CostTerms const t{ cost_terms(l.c, l.g, l.z, l.r, s, one_row(p)) };
        CHECK(t.loop_unanchored == ((mode == 1) ? 1 : 0));
        CHECK(cost_of(t, one_row(p)).t0_violations == t.loop_unanchored);
      }
    }
  }
}

TEST_CASE("gauntlet: a loop pinned to a ruled top band's face leaves the rule") {
  // A ruled top band and the top-face placement: the legs end on the band's bottom edge.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Chart const probe{ loaded("room.scav") };
    uint32_t const idle{ state_named(probe, "Idle") };
    REQUIRE(idle != INVALID);
    std::vector<scav_box_space> rows(probe.states.size());
    rows[idle].h_before = 2 * p.font_size_grid;
    rows[idle].ruled = 1;
    std::vector<scav_path_box> const boxes{
      label_boxes(probe, 3 * p.font_size_grid, p.font_size_grid)
    };
    scav_spaces s{ spaces_of(rows) };
    s.path_box = boxes.data();
    s.n_path_box = static_cast<uint32_t>(boxes.size());
    s.path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box));
    SearchPins const seed{ .loops = {
                               { .state = StateId{ idle }, .face = 2, .end = 1 } } };
    Laid l;
    lay("room.scav", one_row(p), l, s, &seed);
    uint32_t const poll{ from_named(l.c, idle) };
    REQUIRE(poll != INVALID);
    REQUIRE(inner_loop(l.c, poll));
    scav_rect const &head{ l.z.before[idle] };
    scav_span const route{ l.r.route[poll] };
    REQUIRE(route.len == 4);
    scav_point const *const pt{ l.r.points.data() + route.off };
    CHECK(pt[0].y == (head.y + head.h));
    CHECK(pt[3].y == (head.y + head.h));
    CHECK(pt[1].y > (head.y + head.h));
    loop_lands(l, poll, p.sub_sep);
    CHECK_FALSE(any_band_entered(l));
    CHECK(
        cost_of(cost_terms(l.c, l.g, l.z, l.r, s, one_row(p)), one_row(p)).t0_violations ==
        0);
  }
}

namespace {

// `room`'s spaces: Idle's row `idle_box`, a three-em label per loop.
struct RoomSpaces {
  std::vector<scav_box_space> rows;
  std::vector<scav_path_box> boxes;
  scav_spaces s{};
};

uint32_t room_spaces(scav_profile const &p,
                     scav_box_space const &idle_box,
                     RoomSpaces &out) {
  Chart const probe{ loaded("room.scav") };
  uint32_t const idle{ state_named(probe, "Idle") };
  REQUIRE(idle != INVALID);
  out.rows.assign(probe.states.size(), scav_box_space{});
  out.rows[idle] = idle_box;
  out.boxes = label_boxes(probe, 3 * p.font_size_grid, p.font_size_grid);
  out.s = spaces_of(out.rows);
  out.s.path_box = out.boxes.data();
  out.s.n_path_box = static_cast<uint32_t>(out.boxes.size());
  out.s.path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box));
  return idle;
}

}  // namespace

TEST_CASE("gauntlet: a loop never takes the face of a band with no rule") {
  // A name band with no rule: neither the unpinned placement nor a search takes the top
  // face, and a search under a wide unruled band turns its loops to the bottom face.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    RoomSpaces sp;
    uint32_t const idle{ room_spaces(p, { .h_before = 2 * p.font_size_grid }, sp) };
    for (scav_profile const &run : { one_row(p), p }) {
      Laid l;
      lay("room.scav", run, l, sp.s, nullptr);
      CHECK(loop_place(l.z, idle).face != 2);
      CHECK(cost_terms(l.c, l.g, l.z, l.r, sp.s, run).loop_unanchored == 0);
    }
  }
  scav_profile const p{ readable() };
  Chart const probe{ loaded("rooms.scav") };
  uint32_t const busy{ state_named(probe, "Busy") };
  REQUIRE(busy != INVALID);
  std::vector<scav_box_space> rows(probe.states.size());
  rows[busy].h_before = 2 * p.font_size_grid;
  rows[busy].min_w = 100 * p.font_size_grid;
  std::vector<scav_path_box> const boxes{
    label_boxes(probe, 2 * p.font_size_grid, p.font_size_grid)
  };
  scav_spaces s{ spaces_of(rows) };
  s.path_box = boxes.data();
  s.n_path_box = static_cast<uint32_t>(boxes.size());
  s.path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box));
  Laid searched;
  lay("rooms.scav", p, searched, s, nullptr);
  CHECK(loop_place(searched.z, busy).face == 3);
  CHECK_FALSE(std::ranges::any_of(searched.pins.loops, [&](LoopPin const &pin) {
    return (pin.state.v == busy) && (pin.face == 2);
  }));
  CHECK(cost_of(cost_terms(searched.c, searched.g, searched.z, searched.r, s, p), p)
            .t0_violations == 0);
}

TEST_CASE("gauntlet: a loop pinned to the face of a band with no rule counts in Tier 0") {
  // The pin holds: the legs end on the band's edge, and the loop counts once.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    RoomSpaces sp;
    uint32_t const idle{ room_spaces(p, { .h_before = 2 * p.font_size_grid }, sp) };
    SearchPins const seed{ .loops = {
                               { .state = StateId{ idle }, .face = 2, .end = 1 } } };
    Laid l;
    lay("room.scav", one_row(p), l, sp.s, &seed);
    REQUIRE(l.z.loop_place.size() > idle);
    CHECK(l.z.loop_place[idle] == 5);
    uint32_t const poll{ from_named(l.c, idle) };
    REQUIRE(poll != INVALID);
    loop_lands(l, poll, p.sub_sep);
    CostTerms const t{ cost_terms(l.c, l.g, l.z, l.r, sp.s, one_row(p)) };
    CHECK(t.loop_unanchored == 1);
    CHECK(cost_of(t, one_row(p)).t0_violations == 1);
  }
}

TEST_CASE(
    "gauntlet: a loop with every face banded and none ruled takes the default face") {
  // No face is eligible: the unpinned placement and a search both lay out, on the right
  // face, and Tier 0 counts the loop.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    int32_t const band{ 2 * p.font_size_grid };
    RoomSpaces sp;
    uint32_t const idle{ room_spaces(
        p,
        { .h_before = band, .h_after = band, .w_before = band, .w_after = band },
        sp) };
    for (scav_profile const &run : { one_row(p), p }) {
      Laid l;
      lay("room.scav", run, l, sp.s, nullptr);
      CHECK(loop_place(l.z, idle).face == 1);
      uint32_t const poll{ from_named(l.c, idle) };
      REQUIRE(poll != INVALID);
      loop_lands(l, poll, p.sub_sep);
      CHECK(cost_terms(l.c, l.g, l.z, l.r, sp.s, run).loop_unanchored == 1);
    }
  }
}

TEST_CASE(
    "gauntlet: the search turns a loop room under a wide description to save height") {
  // `rooms` under a wide top band: three loops side by side take less height than three
  // rows, so the searched drawing pins a top or bottom face.
  scav_profile const p{ readable() };
  Chart const probe{ loaded("rooms.scav") };
  uint32_t const busy{ state_named(probe, "Busy") };
  REQUIRE(busy != INVALID);
  std::vector<scav_box_space> rows(probe.states.size());
  rows[busy].h_before = 2 * p.font_size_grid;
  rows[busy].min_w = 100 * p.font_size_grid;
  std::vector<scav_path_box> const boxes{
    label_boxes(probe, 2 * p.font_size_grid, p.font_size_grid)
  };
  scav_spaces s{ spaces_of(rows) };
  s.path_box = boxes.data();
  s.n_path_box = static_cast<uint32_t>(boxes.size());
  s.path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box));
  Laid searched;
  lay("rooms.scav", p, searched, s, nullptr);
  CHECK(loop_place(searched.z, busy).face >= 2);
  CHECK(std::ranges::any_of(searched.pins.loops,
                            [&](LoopPin const &pin) { return pin.state.v == busy; }));
  SearchPins const stacked{ .loops = {
                                { .state = StateId{ busy }, .face = 1, .end = 1 } } };
  Laid unturned;
  lay("rooms.scav", one_row(p), unturned, s, &stacked);
  CHECK(searched.z.state[busy].h < unturned.z.state[busy].h);
  for (uint32_t t = 0; t < searched.c.transitions.size(); ++t) {
    if (inner_loop(searched.c, t)) { loop_lands(searched, t, p.sub_sep); }
  }
  CHECK(cost_of(cost_terms(searched.c, searched.g, searched.z, searched.r, s, p), p)
            .t0_violations == 0);
}

TEST_CASE(
    "gauntlet: a loop room that sits alike at either end of its face lays out alike") {
  // Each inner-loop placement against the other end of its face: where `loop_room_unmoved`
  // holds both lay out alike; on `rooms` widened past its loops it fails.
  scav_profile const p{ one_row(readable()) };
  uint32_t alike{ 0 };
  uint32_t apart{ 0 };
  for (char const *name : { "room.scav", "inloop.scav", "rooms.scav" }) {
    CAPTURE(name);
    Chart const probe{ loaded(name) };
    std::vector<scav_box_space> rows(probe.states.size());
    uint32_t const busy{ state_named(probe, "Busy") };
    if (std::string_view{ name } == "rooms.scav") {
      REQUIRE(busy != INVALID);
      rows[busy].min_w = 100 * p.font_size_grid;
    }
    std::vector<scav_path_box> const boxes{
      label_boxes(probe, 3 * p.font_size_grid, p.font_size_grid)
    };
    scav_spaces s{ spaces_of(rows) };
    s.path_box = boxes.data();
    s.n_path_box = static_cast<uint32_t>(boxes.size());
    s.path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box));
    for (uint32_t st = 0; st < probe.states.size(); ++st) {
      bool looped{ false };
      for (uint32_t t = 0; t < probe.transitions.size(); ++t) {
        looped = looped || ((probe.transitions[t].src.v == st) && inner_loop(probe, t));
      }
      if (!looped) { continue; }
      CAPTURE(st);
      for (uint32_t k = 0; k < 8; ++k) {
        CAPTURE(k);
        SearchPins const at{
          .loops = { { .state = StateId{ st }, .face = k / 2, .end = k % 2 } }
        };
        SearchPins const other{
          .loops = { { .state = StateId{ st }, .face = k / 2, .end = (k % 2) ^ 1U } }
        };
        Laid drawn;
        lay(name, p, drawn, s, &at);
        Laid flipped;
        lay(name, p, flipped, s, &other);
        auto const rect = [](scav_rect const &a, scav_rect const &b) {
          return (a.x == b.x) && (a.y == b.y) && (a.w == b.w) && (a.h == b.h);
        };
        bool const alike_drawn{
          std::ranges::equal(drawn.z.state, flipped.z.state, rect) &&
          std::ranges::equal(drawn.z.loop, flipped.z.loop, rect) &&
          std::ranges::equal(drawn.z.sub, flipped.z.sub, rect) &&
          std::ranges::equal(drawn.r.points, flipped.r.points, same)
        };
        if (loop_room_unmoved(drawn.c, drawn.z, st, k ^ 1U)) {
          CHECK(alike_drawn);
          ++alike;
        } else {
          ++apart;
        }
      }
    }
  }
  CHECK(alike > 0);
  CHECK(apart > 0);
}

TEST_CASE("gauntlet: an external self-loop leaves its state and returns to it outside") {
  // `tick` is a loop off one face of Waiting: both ends on its border at least a clearance
  // apart, and every corner outside it.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("loop.scav", p, l);
    uint32_t const waiting{ state_named(l.c, "Waiting") };
    REQUIRE(waiting != INVALID);
    uint32_t tick{ INVALID };
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      Transition const &tr{ l.c.transitions[t] };
      if ((tr.src.v == waiting) && (tr.dst.v == waiting)) { tick = t; }
    }
    REQUIRE(tick != INVALID);
    scav_rect const &box{ l.z.state[waiting] };
    scav_span const route{ l.r.route[tick] };
    REQUIRE(route.len >= 4);
    scav_point const *const pt{ l.r.points.data() + route.off };
    scav_point const first{ pt[0] };
    scav_point const last{ pt[route.len - 1] };
    CHECK(on_border(first, box));
    CHECK(on_border(last, box));
    Wide const apart{ imax(imax(Wide{ first.x } - last.x, Wide{ last.x } - first.x),
                           imax(Wide{ first.y } - last.y, Wide{ last.y } - first.y)) };
    CHECK(apart >= route_clearance(p));
    for (uint32_t k = 1; (k + 1) < route.len; ++k) {
      CAPTURE(k);
      CHECK_FALSE(strictly_inside(pt[k], box));
    }
  }
}

TEST_CASE("gauntlet: an inner or outer loop's label lies within a leader of its route") {
  // Boxes sized like real text: 0.55 em a character plus `pad` wide, one line tall.
  struct Loops {
    char const *name;
    uint32_t inner, outer;
  };
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    for (Loops const &want : { Loops{ .name = "inloop.scav", .inner = 4, .outer = 0 },
                               Loops{ .name = "loop.scav", .inner = 1, .outer = 1 } }) {
      CAPTURE(want.name);
      Chart const probe{ loaded(want.name) };
      std::vector<scav_path_box> boxes;
      for (uint32_t t = 0; t < probe.transitions.size(); ++t) {
        int32_t const chars{ static_cast<int32_t>(probe.transitions[t].label.len) };
        if (chars == 0) { continue; }
        boxes.push_back({ .subject = t,
                          .w = ((chars * p.font_size_grid * 11) / 20) + p.pad,
                          .h = label_line_height(p),
                          .order = 0 });
      }
      scav_spaces const s{ .path_box = boxes.data(),
                           .n_path_box = static_cast<uint32_t>(boxes.size()),
                           .path_box_stride =
                               static_cast<uint32_t>(sizeof(scav_path_box)) };
      Laid l;
      lay(want.name, p, l, s, nullptr);
      REQUIRE(l.r.placed.size() == boxes.size());
      uint32_t inner{ 0 };
      uint32_t outer{ 0 };
      for (uint32_t i = 0; i < boxes.size(); ++i) {
        uint32_t const t{ boxes[i].subject };
        if (l.c.transitions[t].src != l.c.transitions[t].dst) { continue; }
        CAPTURE(t);
        ++(inner_loop(l.c, t) ? inner : outer);
        scav_span const route{ l.r.route[t] };
        REQUIRE(route.len >= 2);
        Wide gap{ -1 };
        for (uint32_t k = 0; (k + 1) < route.len; ++k) {
          Wide const away{ chebyshev_gap(
              l.r.placed[i],
              span_rect(l.r.points[route.off + k], l.r.points[route.off + k + 1])) };
          gap = (gap < 0) ? away : imin(gap, away);
        }
        CHECK(gap <= label_leader(p));
      }
      CHECK(inner == want.inner);
      CHECK(outer == want.outer);
      CHECK(cost_terms(l.c, l.g, l.z, l.r, s, p).label_far == 0);
    }
  }
}

TEST_CASE("gauntlet: a fan-in's arrivals are four arrows, none sharing a line") {
  // Each arrival ends at its own point on Fault, and no two share any run. Labels are
  // boxes sized like real text: 0.55 em a character plus `pad` wide, one line tall.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Chart const probe{ loaded("fanin.scav") };
    std::vector<scav_path_box> boxes;
    for (uint32_t t = 0; t < probe.transitions.size(); ++t) {
      int32_t const chars{ static_cast<int32_t>(probe.transitions[t].label.len) };
      if (chars == 0) { continue; }
      boxes.push_back({ .subject = t,
                        .w = ((chars * p.font_size_grid * 11) / 20) + p.pad,
                        .h = label_line_height(p),
                        .order = 0 });
    }
    scav_spaces const s{ .path_box = boxes.data(),
                         .n_path_box = static_cast<uint32_t>(boxes.size()),
                         .path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box)) };
    Laid l;
    lay("fanin.scav", p, l, s, nullptr);
    uint32_t const fault{ state_named(l.c, "Fault") };
    REQUIRE(fault != INVALID);
    std::vector<uint32_t> into;
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      if ((l.r.route[t].len >= 2) && (l.c.transitions[t].dst.v == fault)) {
        into.push_back(t);
      }
    }
    REQUIRE(into.size() == 4);
    for (uint32_t const t : into) {
      scav_span const a{ l.r.route[t] };
      CHECK(on_border(l.r.points[a.off + a.len - 1], l.z.state[fault]));
      for (uint32_t const u : into) {
        if (u <= t) { continue; }
        scav_span const b{ l.r.route[u] };
        CAPTURE(t);
        CAPTURE(u);
        CHECK_FALSE(same(l.r.points[a.off + a.len - 1], l.r.points[b.off + b.len - 1]));
        Wide shared{ 0 };
        for (uint32_t i = 0; (i + 1) < a.len; ++i) {
          for (uint32_t j = 0; (j + 1) < b.len; ++j) {
            shared += run_shared(l.r.points[a.off + i],
                                 l.r.points[a.off + i + 1],
                                 l.r.points[b.off + j],
                                 l.r.points[b.off + j + 1]);
          }
        }
        CHECK(shared == 0);
      }
    }
  }
}

TEST_CASE(
    "gauntlet: a wide fan-in's legs into their last bends cross no arrival's run in") {
  // On each face of Fault, the leg into one arrival's last bend crosses no other arrival's
  // final leg, and no two arrivals share an end.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("fanwide.scav", one_row(p), l);
    uint32_t const fault{ state_named(l.c, "Fault") };
    REQUIRE(fault != INVALID);
    scav_rect const box{ l.z.state[fault] };
    std::vector<uint32_t> into;
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      if ((l.r.route[t].len >= 2) && (l.c.transitions[t].dst.v == fault)) {
        into.push_back(t);
      }
    }
    REQUIRE(into.size() == 8);
    for (uint32_t const t : into) {
      scav_span const a{ l.r.route[t] };
      scav_point const end_a{ l.r.points[a.off + a.len - 1] };
      for (uint32_t const u : into) {
        if (u == t) { continue; }
        scav_span const b{ l.r.route[u] };
        scav_point const end_b{ l.r.points[b.off + b.len - 1] };
        CAPTURE(t);
        CAPTURE(u);
        CHECK_FALSE(same(end_a, end_b));
        if ((a.len < 3) || (face_of(end_a, box) != face_of(end_b, box))) { continue; }
        CHECK_FALSE(crosses(l.r.points[a.off + a.len - 3],
                            l.r.points[a.off + a.len - 2],
                            l.r.points[b.off + b.len - 2],
                            end_b));
      }
    }
  }
}

TEST_CASE("gauntlet: a kick's descent reaches the basin its near-tied runner-up opens") {
  // `fanwide` at the CLI's real-text spaces, culled: no dearer than the basin `S1` at rank
  // 3 opens, with the start dot seated on `S0`.
  scav_profile p{ readable() };
  REQUIRE(profile_search("culled", p));
  Chart const probe{ loaded("fanwide.scav") };
  std::vector<scav_box_space> rows(probe.states.size());
  for (uint32_t st = 0; st < probe.states.size(); ++st) {
    if (probe.states[st].kind == StateKind::Normal) { rows[st].h_before = 397; }  // title
  }
  uint32_t const fault{ state_named(probe, "Fault") };
  uint32_t const s0{ state_named(probe, "S0") };
  uint32_t const s1{ state_named(probe, "S1") };
  REQUIRE(fault != INVALID);
  REQUIRE(s0 != INVALID);
  REQUIRE(s1 != INVALID);
  rows[fault].min_w = 832;  // `Fault`'s title
  std::vector<scav_path_clear> clear(probe.transitions.size(),
                                     { .src = 0, .dst = 96 });  // arrowheads
  scav_spaces s{ spaces_of(rows) };
  s.path_clear = clear.data();
  s.n_path_clear = static_cast<uint32_t>(clear.size());
  s.path_clear_stride = static_cast<uint32_t>(sizeof(scav_path_clear));

  SearchPins const runner_up{ .ranks = { { .state = StateId{ fault }, .rank = 5 },
                                         { .state = StateId{ s1 }, .rank = 3 } },
                              .orients = { { .frame = SubmachineId{ 0 } } } };
  Laid opened;
  lay("fanwide.scav", p, opened, s, &runner_up);
  Cost const want{ cost_of(cost_terms(opened.c, opened.g, opened.z, opened.r, s, p), p) };
  REQUIRE(want.t0_violations == 0);

  Laid l;
  lay("fanwide.scav", p, l, s, nullptr);
  Cost const got{ cost_of(cost_terms(l.c, l.g, l.z, l.r, s, p), p) };
  CAPTURE(want.t2);
  CAPTURE(got.t2);
  CHECK_FALSE(cost_less(want, got));
  uint32_t dot{ INVALID };
  for (uint32_t st = 0; st < l.c.states.size(); ++st) {
    if (l.c.states[st].kind == StateKind::Initial) { dot = st; }
  }
  REQUIRE(dot != INVALID);
  scav_rect const at{ l.z.state[dot] };
  scav_rect const into{ l.z.state[s0] };
  // Seated on `S0`: centred on it, a node gap across the ranks or a rank gap along them.
  bool const down{ l.o.sub_down[0] != 0 };
  bool const beside{ (at.y + (at.h / 2)) == (into.y + (into.h / 2)) };  // left of `S0`
  bool const over{ (at.x + (at.w / 2)) == (into.x + (into.w / 2)) };    // above `S0`
  CHECK((beside || over));
  if (beside) { CHECK((at.x + at.w + (down ? p.node_sep : p.rank_sep)) == into.x); }
  if (over) { CHECK((at.y + at.h + (down ? p.rank_sep : p.node_sep)) == into.y); }
}

namespace {

// The seats a face `len` long holds a line of text apart, inside its corner insets.
Wide seats_on(int32_t len, int32_t arc, scav_profile const &p) {
  Wide const inset{ imin(imax(route_clearance(p), arc), len / 2) };
  Wide const pitch{ imax(route_clearance(p), label_line_height(p)) };
  return ((Wide{ len } - (2 * inset)) / pitch) + 1;
}

}  // namespace

TEST_CASE("gauntlet: a hub's faces seat every end a line of text apart") {
  // Seventeen route ends against a natural box whose faces seat ten. The fast tier lays
  // out each row with its candidate list alone.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    if (scav::test::corpus_light()) {
      ListedOnly const listed;
      lay("hub.scav", p, l, {}, nullptr);
    } else {
      lay("hub.scav", p, l);
    }
    uint32_t const hub{ state_named(l.c, "Hub") };
    REQUIRE(hub != INVALID);
    scav_rect const box{ l.z.state[hub] };
    std::vector<scav_point> ends;
    std::vector<scav_point> arrivals;
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      scav_span const route{ l.r.route[t] };
      REQUIRE(route.len >= 2);
      Transition const &tr{ l.c.transitions[t] };
      if (tr.src.v == hub) { ends.push_back(l.r.points[route.off]); }
      if (tr.dst.v == hub) {
        ends.push_back(l.r.points[route.off + route.len - 1]);
        arrivals.push_back(ends.back());
      }
    }
    REQUIRE(ends.size() == 17);
    int32_t const arc{ state_corner_radius(StateKind::Normal, box, p.pad) };
    Wide const capacity{ (2 * seats_on(box.w, arc, p)) + (2 * seats_on(box.h, arc, p)) };
    CAPTURE(box.w);
    CAPTURE(box.h);
    CHECK(capacity >= 17);
    for (scav_point const end : ends) { CHECK(face_of(end, box) < 4); }
    // An arrival's point is its own: no other end at the hub shares it.
    for (scav_point const arrival : arrivals) {
      CAPTURE(arrival.x);
      CAPTURE(arrival.y);
      CHECK(std::ranges::count_if(ends, [&](scav_point e) { return same(e, arrival); }) ==
            1);
    }
    CHECK(cost_of(cost_columns(l.c, l.g, p), p).t0_violations == 0);
  }
}

namespace {

// Every grow kick the search of gauntlet chart `name` at `p` scored, from its outline.
std::vector<TraceEvent> grow_kicks(char const *name, scav_profile const &p, Chart &c) {
  c = loaded(name);
  std::vector<scav_placed> placed;
  std::vector<Diagnostic> diags;
  TraceRecord t;
  trace_outline_set(&t);
  bool const ran{
    layout_run(c, {}, { .profile = p, .router = 0, .threads = 1 }, placed, diags)
  };
  trace_outline_set(nullptr);
  REQUIRE(ran);
  std::vector<TraceEvent> out;
  for (TraceEvent const &e : t.events()) {
    if ((e.kind == TraceKind::KickScored) && (e.search.move == TRACE_MOVE_GROW)) {
      out.push_back(e);
    }
  }
  return out;
}

}  // namespace

TEST_CASE("gauntlet: a hub over its seats is offered every shape up to four times them") {
  // The default seats five a face; a round's kicks ask 5, 10, 15 or 20 of each face pair,
  // every shape whose long side stays within twice its short one, in the hub's frame. A
  // search with no cap on a round's kicks, on row 0.
  for (scav_profile p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    REQUIRE(profile_search("culled", p));
    p.portfolio_m = 1;
    Chart c;
    std::vector<TraceEvent> kicks{ grow_kicks("hub.scav", p, c) };
    uint32_t const hub{ state_named(c, "Hub") };
    std::erase_if(kicks, [hub](TraceEvent const &e) { return e.search.state != hub; });
    auto const five{ static_cast<int32_t>(face_length(5, p.pad, p)) };
    int32_t const arc{ state_corner_radius(StateKind::Normal,
                                           { .x = 0, .y = 0, .w = five, .h = five },
                                           p.pad) };
    std::vector<std::pair<uint32_t, uint32_t>> want;
    for (uint32_t const w : { 5U, 10U, 15U, 20U }) {
      for (uint32_t const h : { 5U, 10U, 15U, 20U }) {
        auto const len = [&](uint32_t n) {
          return static_cast<int32_t>(face_length(n, arc, p));
        };
        if (((w != 5) || (h != 5)) && (long_side_excess(len(w), len(h)) == 0)) {
          want.emplace_back(w, h);
        }
      }
    }
    REQUIRE(kicks.size() >= want.size());
    for (size_t k = 0; k < want.size(); ++k) {
      CAPTURE(k);
      CHECK(kicks[k].frame == c.states[hub].parent.v);
      CHECK(kicks[k].search.seats_w == want[k].first);
      CHECK(kicks[k].search.seats_h == want[k].second);
    }
    CHECK(std::ranges::any_of(want, [](auto const &s) { return s.first != s.second; }));
    CHECK(
        std::ranges::none_of(want, [](auto const &s) { return s.first * 2 <= s.second; }));
  }
}

TEST_CASE("gauntlet: a chart with no state over its seats grows none") {
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Chart c;
    CHECK(grow_kicks("roundtrip.scav", p, c).empty());
  }
}

TEST_CASE("gauntlet: a grow pin the search starts from outlasts the kicks it takes") {
  // `Left` seeded six seats a side; every kick a row takes starts from the pin. The culled
  // search, whose rounds take kicks here.
  Chart c{ loaded("mixed.scav") };
  REQUIRE(state_named(c, "Left") == 0);
  SearchPins const seed{ .grows = { { .state = StateId{ 0 }, .w = 1, .h = 6 } } };
  scav_profile p{ readable() };
  REQUIRE(profile_search("culled", p));
  std::vector<scav_placed> placed;
  std::vector<Diagnostic> diags;
  SearchPins taken;
  TraceRecord t;
  trace_outline_set(&t);
  bool const ran{ layout_run(c,
                             {},
                             { .profile = p, .router = 0, .threads = 1 },
                             placed,
                             diags,
                             nullptr,
                             nullptr,
                             INVALID,
                             nullptr,
                             &taken,
                             &seed) };
  trace_outline_set(nullptr);
  REQUIRE(ran);
  CHECK(std::ranges::any_of(t.events(), [](TraceEvent const &e) {
    return e.kind == TraceKind::KickTaken;
  }));
  auto const kept{ std::ranges::find_if(taken.grows,
                                        [](GrowPin const &g) { return g.state.v == 0; }) };
  REQUIRE(kept != taken.grows.end());
  CHECK(kept->w >= 1);
  CHECK(kept->h >= 6);
}

namespace {

// Every event the whole search of gauntlet chart `name` at `p` under `s` emits, on one
// thread; `c` gets the chart as laid out.
std::vector<TraceEvent> searched(char const *name,
                                 scav_profile const &p,
                                 scav_spaces const &s,
                                 Chart &c) {
  c = loaded(name);
  std::vector<scav_placed> placed;
  std::vector<Diagnostic> diags;
  TraceRecord t{ c };
  trace_sink_set(&t);
  bool const ran{
    layout_run(c, s, { .profile = p, .router = 0, .threads = 1 }, placed, diags)
  };
  trace_sink_set(nullptr);
  REQUIRE(ran);
  return t.events();
}

}  // namespace

TEST_CASE(
    "gauntlet: a scored move carries its charge and whether a candidate list held it") {
  // `corner`'s rounds offer more moves than the fast schedule's list holds; culled runs no
  // list, and fast searches each row again without one. A trace prices every move.
  for (char const *search : { "fast", "culled" }) {
    CAPTURE(search);
    scav_profile p{ readable() };
    REQUIRE(profile_search(search, p));
    bool const listed{ p.candidate_list != 0 };
    Chart c;
    std::array<uint32_t, 3> by{};  // scores per `MoveListed`, less the deferred
    uint32_t charged{ 0 };
    uint32_t deferred{ 0 };
    for (TraceEvent const &e : searched("corner.scav", p, {}, c)) {
      if (e.kind != TraceKind::CandidateScored) { continue; }
      if (e.pass == static_cast<uint16_t>(MoveVerdict::Deferred)) {
        CHECK(e.score.listed == static_cast<uint16_t>(MoveListed::Unlisted));
        ++deferred;
        continue;
      }
      REQUIRE(e.score.listed < by.size());
      ++by[e.score.listed];
      CHECK(e.score.charge >= 0);
      charged += (e.score.charge > 0) ? 1U : 0U;
    }
    CHECK(charged > 0);
    CHECK(by[static_cast<uint32_t>(MoveListed::Unlisted)] > 0);
    CHECK((by[static_cast<uint32_t>(MoveListed::Held)] > 0) == listed);
    CHECK((by[static_cast<uint32_t>(MoveListed::Waited)] > 0) == listed);
    CHECK((deferred > 0) == listed);
  }
}

TEST_CASE("gauntlet: asking for charges changes no cost term") {
  for (char const *name : { "corner.scav", "transit.scav" }) {
    CAPTURE(name);
    scav_profile const p{ readable() };
    Laid l;
    lay(name, one_row(p), l);
    CostContext const ctx{ cost_context(l.c, l.g) };
    PodVector<uint8_t> party;
    PodVector<Wide> charge;
    CostTerms const plain{ cost_terms(ctx, l.c, l.g, l.z, l.r, {}, p) };
    CostTerms const charged{ cost_terms(ctx, l.c, l.g, l.z, l.r, {}, p, &party, &charge) };
    CHECK(tier0_terms(plain) == tier0_terms(charged));
    CHECK(cost_shares(plain, p) == cost_shares(charged, p));
    CHECK(cost_of(plain, p).t2 == cost_of(charged, p).t2);
    CHECK(std::ranges::any_of(charge, [](Wide w) { return w > 0; }));
  }
}

namespace {

// The Chebyshev gap from `box` to the nearest leg of route `t`.
Wide gap_to_route(Laid const &l, uint32_t t, scav_rect const &box) {
  scav_span const route{ l.r.route[t] };
  Wide gap{ -1 };
  for (uint32_t k = 0; (k + 1) < route.len; ++k) {
    Wide const away{ chebyshev_gap(
        box,
        span_rect(l.r.points[route.off + k], l.r.points[route.off + k + 1])) };
    gap = (gap < 0) ? away : imin(gap, away);
  }
  return gap;
}

}  // namespace

TEST_CASE(
    "gauntlet: an inner loop's label lies within a leader at a pad wider than an em") {
  for (scav_profile base : { readable(), compact() }) {
    base.pad = 3 * base.font_size_grid;
    REQUIRE(profile_validate(base));
    CAPTURE(base.profile_id);
    Chart const probe{ loaded("inloop.scav") };
    std::vector<scav_path_box> boxes;
    for (uint32_t t = 0; t < probe.transitions.size(); ++t) {
      if (probe.transitions[t].label.len == 0) { continue; }
      boxes.push_back({ .subject = t,
                        .w = 4 * base.font_size_grid,
                        .h = label_line_height(base),
                        .order = 0 });
    }
    scav_spaces const s{ .path_box = boxes.data(),
                         .n_path_box = static_cast<uint32_t>(boxes.size()),
                         .path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box)) };
    Laid l;
    lay("inloop.scav", base, l, s, nullptr);
    REQUIRE(l.r.placed.size() == boxes.size());
    uint32_t loops{ 0 };
    for (uint32_t i = 0; i < boxes.size(); ++i) {
      if (!inner_loop(l.c, boxes[i].subject)) { continue; }
      CAPTURE(boxes[i].subject);
      ++loops;
      Wide const gap{ gap_to_route(l, boxes[i].subject, l.r.placed[i]) };
      CHECK(gap >= 0);
      CHECK(gap <= label_leader(base));
    }
    CHECK(loops == 4);
    CHECK(cost_terms(l.c, l.g, l.z, l.r, s, base).label_far == 0);
  }
}

TEST_CASE("gauntlet: every box of an inner loop's three-box label lies within a leader") {
  // Three boxes per label, each two lines tall: the stack is taller than the least lane.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Chart const probe{ loaded("inloop.scav") };
    std::vector<scav_path_box> boxes;
    for (uint32_t t = 0; t < probe.transitions.size(); ++t) {
      if (probe.transitions[t].label.len == 0) { continue; }
      for (uint32_t k = 0; k < 3; ++k) {
        boxes.push_back({ .subject = t,
                          .w = (2 + static_cast<int32_t>(k)) * p.font_size_grid,
                          .h = 2 * label_line_height(p),
                          .order = k });
      }
    }
    scav_spaces const s{ .path_box = boxes.data(),
                         .n_path_box = static_cast<uint32_t>(boxes.size()),
                         .path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box)) };
    Laid l;
    lay("inloop.scav", p, l, s, nullptr);
    REQUIRE(l.r.placed.size() == boxes.size());
    uint32_t stacked{ 0 };
    for (uint32_t i = 0; i < boxes.size(); ++i) {
      if (!inner_loop(l.c, boxes[i].subject)) { continue; }
      CAPTURE(boxes[i].subject);
      CAPTURE(boxes[i].order);
      ++stacked;
      Wide const gap{ gap_to_route(l, boxes[i].subject, l.r.placed[i]) };
      CHECK(gap >= 0);
      CHECK(gap <= label_leader(p));
    }
    CHECK(stacked == 12);
    CHECK(cost_terms(l.c, l.g, l.z, l.r, s, p).label_far == 0);
  }
}

TEST_CASE("gauntlet: crossings into decorated composites keep clear of every band") {
  // Headers everywhere and footers on composites: ports take side faces, nothing enters
  // a band, and an internal transition into a composite's depth starts on its border.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Chart const probe{ loaded("mixed.scav") };
    std::vector<scav_box_space> rows(probe.states.size());
    for (uint32_t st = 0; st < probe.states.size(); ++st) {
      if (probe.states[st].kind != StateKind::Normal) { continue; }
      rows[st].h_before = 2 * p.font_size_grid;
      if (probe.states[st].submachines.len != 0) { rows[st].h_after = p.font_size_grid; }
    }
    scav_spaces const s{ spaces_of(rows) };
    Laid l;
    lay("mixed.scav", p, l, s, nullptr);
    CHECK_FALSE(any_band_entered(l));
    CHECK(cost_terms(l.c, l.g, l.z, l.r, s, p).through_band == 0);
    for (scav_port_slot const &slot : l.r.slots) { CHECK(slot.side < 2); }
    uint32_t const left{ state_named(l.c, "Left") };
    uint32_t const core{ state_named(l.c, "Core") };
    REQUIRE(left != INVALID);
    REQUIRE(core != INVALID);
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      Transition const &tr{ l.c.transitions[t] };
      if ((tr.src.v != left) || (tr.dst.v != core)) { continue; }
      scav_span const route{ l.r.route[t] };
      REQUIRE(route.len >= 2);
      CHECK(on_border(l.r.points[route.off], l.z.state[left]));
      CHECK(on_border(l.r.points[route.off + route.len - 1], l.z.state[core]));
    }
  }
}

namespace {

// The one transition from `src` to `dst`, by state name.
uint32_t between(Chart const &c, std::string_view src, std::string_view dst) {
  uint32_t const a{ state_named(c, src) };
  uint32_t const b{ state_named(c, dst) };
  for (uint32_t t = 0; t < c.transitions.size(); ++t) {
    if ((c.transitions[t].src.v == a) && (c.transitions[t].dst.v == b)) { return t; }
  }
  return INVALID;
}

// `inward` with Box's frame running down under a header, and a footer where `footer` is
// set; no route runs flush along a box or enters a wall.
void inward_down(scav_profile const &p, bool footer, Laid &l, uint32_t &frame) {
  Chart const probe{ loaded("inward.scav") };
  uint32_t const box{ state_named(probe, "Box") };
  REQUIRE(box != INVALID);
  REQUIRE(probe.states[box].submachines.len == 1);
  frame = probe.submachine_ids[probe.states[box].submachines.off].v;
  std::vector<scav_box_space> rows(probe.states.size());
  rows[box].h_before = 2 * p.font_size_grid;
  rows[box].h_after = footer ? p.font_size_grid : 0;
  scav_spaces const s{ spaces_of(rows) };
  SearchPins const seed{ .orients = { { .frame = SubmachineId{ frame } } } };
  lay("inward.scav", one_row(p), l, s, &seed);
  REQUIRE(l.o.sub_down[frame] != 0);
  CostTerms const t{ cost_terms(l.c, l.g, l.z, l.r, s, one_row(p)) };
  CHECK(t.flush == 0);
  CHECK(t.through_band == 0);
  CHECK_FALSE(any_band_entered(l));
}

}  // namespace

TEST_CASE("gauntlet: an inner-face end turns off a header onto the unlined rank face") {
  // Box's frame runs down under a header: `reset` starts on Box's bottom and `restart`
  // ends off its top.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    uint32_t frame{ INVALID };
    inward_down(p, false, l, frame);
    uint32_t const box{ state_named(l.c, "Box") };
    uint32_t const reset{ between(l.c, "Box", "Child") };
    uint32_t const restart{ between(l.c, "Other", "Box") };
    REQUIRE(reset != INVALID);
    REQUIRE(restart != INVALID);
    scav_rect const &b{ l.z.state[box] };
    scav_point const first{ l.r.points[l.r.route[reset].off] };
    CHECK(first.y == (b.y + b.h));
    CHECK(first.x > b.x);
    CHECK(first.x < (b.x + b.w));
    scav_span const back{ l.r.route[restart] };
    REQUIRE(back.len >= 2);
    scav_point const last{ l.r.points[back.off + back.len - 1] };
    CHECK(on_border(last, b));
    CHECK(last.y != b.y);
  }
}

TEST_CASE("gauntlet: an inner-face end on a lined face stays on its frame's edge") {
  // A header and a footer line both rank faces of Box's down-running frame; each end sits
  // on the frame's edge, off Box's border.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    uint32_t frame{ INVALID };
    inward_down(p, true, l, frame);
    uint32_t const box{ state_named(l.c, "Box") };
    scav_rect const &f{ l.z.sub[frame] };
    for (uint32_t const t :
         { between(l.c, "Box", "Child"), between(l.c, "Other", "Box") }) {
      REQUIRE(t != INVALID);
      CAPTURE(t);
      scav_span const route{ l.r.route[t] };
      REQUIRE(route.len >= 2);
      bool const leaves{ l.c.transitions[t].src.v == box };
      scav_point const end{ l.r.points[route.off + (leaves ? 0 : (route.len - 1))] };
      CHECK(((end.y == f.y) || (end.y == (f.y + f.h))));
      CHECK_FALSE(on_border(end, l.z.state[box]));
    }
  }
}

TEST_CASE("gauntlet: an inner-face end beside a sibling region sits on the separator") {
  // Row 0 sets the two regions side by side: `light up` starts in the second from the
  // gap between them and `stall` ends in it from the first, each on the divider's line.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("separator.scav", one_row(p), l);
    uint32_t const running{ state_named(l.c, "Running") };
    REQUIRE(running != INVALID);
    REQUIRE(l.c.states[running].submachines.len == 2);
    Span const subs{ l.c.states[running].submachines };
    scav_rect const &motor{ l.z.sub[l.c.submachine_ids[subs.off].v] };
    scav_rect const &light{ l.z.sub[l.c.submachine_ids[subs.off + 1].v] };
    REQUIRE((motor.x + motor.w) < light.x);
    int32_t const divider{ (motor.x + motor.w) + ((light.x - (motor.x + motor.w)) / 2) };
    uint32_t const up{ between(l.c, "Running", "Lit") };
    uint32_t const stall{ between(l.c, "Stopped", "Running") };
    REQUIRE(up != INVALID);
    REQUIRE(stall != INVALID);
    scav_point const first{ l.r.points[l.r.route[up].off] };
    scav_span const route{ l.r.route[stall] };
    REQUIRE(route.len >= 2);
    scav_point const last{ l.r.points[route.off + route.len - 1] };
    for (scav_point const end : { first, last }) {
      CHECK(end.x == divider);
      CHECK(end.y > imax(motor.y, light.y));
      CHECK(end.y < imin(motor.y + motor.h, light.y + light.h));
    }
  }
}

TEST_CASE(
    "gauntlet: a port is reported walled only when every face it could take is lined") {
  // `drop` enters Box: a header alone leaves it another face, and all four lined leave
  // it none.
  scav_router_id id{};
  REQUIRE(router_by_name(reinterpret_cast<scav_byte const *>("orthogonal"), 10, id));
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    for (uint32_t const lined : { 0U, 1U, 4U }) {
      CAPTURE(lined);
      Chart c{ loaded("header.scav") };
      uint32_t const box{ state_named(c, "Box") };
      REQUIRE(box != INVALID);
      std::vector<scav_box_space> rows(c.states.size());
      int32_t const band{ p.font_size_grid };
      rows[box] = { .min_w = 0,
                    .h_before = (lined > 0) ? band : 0,
                    .h_after = (lined > 1) ? band : 0,
                    .w_before = (lined > 1) ? band : 0,
                    .w_after = (lined > 1) ? band : 0 };
      scav_spaces const s{ spaces_of(rows) };
      scav_layout_opts const o{ .profile = one_row(p), .router = id, .threads = 1 };
      std::vector<scav_placed> placed;
      std::vector<Diagnostic> diags;
      TraceRecord trace;
      trace_sink_set(&trace);
      bool const ran{ layout_run(c, s, o, placed, diags) };
      trace_sink_set(nullptr);
      REQUIRE(ran);
      uint32_t walled{ 0 };
      for (TraceEvent const &e : trace.events()) {
        if (e.kind == TraceKind::PortWalled) { ++walled; }
      }
      CHECK((walled > 0) == (lined == 4));
    }
  }
}

TEST_CASE("gauntlet: the shapes still open, counted rather than excused") {
  // Each carve-out from the properties above, counted: a rising count is a regression.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);

    // Row 0 unsearched stacks the regions; each crossing runs square through the divider,
    // so no route doubles back or passes through a box.
    Laid row_zero;
    lay("regions.scav", one_row(p), row_zero);
    REQUIRE(row_zero.tuple == 0);
    uint32_t through{ 0 };
    uint32_t back{ 0 };
    shape_counts(row_zero, through, back);
    CHECK(through == 0);
    CHECK(back == 0);
    // The scorer's through-box count over the run's columns agrees.
    CHECK(cost_columns(row_zero.c, row_zero.g, p).through_box == 0);

    // The shipped drawing, counted here and by the scorer: no route passes through a box
    // or doubles back.
    Laid shipped;
    lay("regions.scav", p, shipped);
    uint32_t shipped_through{ 0 };
    uint32_t shipped_back{ 0 };
    shape_counts(shipped, shipped_through, shipped_back);
    CHECK(shipped_through == 0);
    CHECK(cost_columns(shipped.c, shipped.g, p).through_box == 0);
    CHECK(shipped_back == 0);

    // The face rule picks by per-axis separation: at row 0 one branch stacked below a bar
    // leaves through its short cap.
    Laid fork_zero;
    lay("fork.scav", one_row(p), fork_zero);
    CHECK(capped_branches(fork_zero) == 1);
    // Shipped, no route meets a bar through its cap, or it is a search miss: the pinned
    // uncapped reference meets the check and costs less than the shipped drawing.
    Laid fork_shipped;
    lay("fork.scav", p, fork_shipped);
    if (capped_branches(fork_shipped) != 0) {
      SearchPins uncapped;
      uint32_t row{ INVALID };
      REQUIRE(scav::test::corpus_pins_read(
          "--portfolio-row 0 --rank 2:2 --end 2:0:0:3 --end 0:0:1:0 --orient 0",
          row,
          uncapped));
      REQUIRE(row == 0);
      Laid reference;
      lay("fork.scav", one_row(p), reference, {}, &uncapped);
      Cost const ships_at{ cost_of(cost_columns(fork_shipped.c, fork_shipped.g, p), p) };
      Cost const pinned{ cost_of(cost_columns(reference.c, reference.g, p), p) };
      CAPTURE(ships_at.t2);
      CAPTURE(pinned.t2);
      bool const met{ capped_branches(reference) == 0 };
      bool const cheaper{ cost_less(pinned, ships_at) };
      CHECK(met);
      CHECK(cheaper);
      if (met && cheaper) {
        MESSAGE("miss: fork ships a capped bar; the uncapped reference costs t2 ",
                pinned.t2,
                " against ",
                ships_at.t2);
      }
    }
  }
}

TEST_CASE(
    "gauntlet: a branch to a state level with its bar leaves the out face and turns "
    "once") {
  // `Beside` pinned to the bar's rank, its branch pinned to the bar's bottom face.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    SearchPins const down{ .orients = { { .frame = SubmachineId{ 0 } } } };
    Laid bare;
    lay("beside.scav", one_row(p), bare, {}, &down);
    uint32_t const bar{ state_named(bare.c, "Split") };
    uint32_t const beside{ state_named(bare.c, "Beside") };
    uint32_t const branch{ between(bare.c, "Split", "Beside") };
    REQUIRE(bar != INVALID);
    REQUIRE(beside != INVALID);
    REQUIRE(branch != INVALID);
    uint32_t const rank{ bare.o.nodes[bare.o.state_node[bar]].rank };
    SearchPins const seed{
      .ranks = { { .state = StateId{ beside }, .rank = rank } },
      .ends = { { .trans = TransId{ branch }, .leg = 0, .end = 0, .face = 3 } },
      .orients = { { .frame = SubmachineId{ 0 } } },
    };
    Laid l;
    lay("beside.scav", one_row(p), l, {}, &seed);
    scav_rect const from{ l.z.state[bar] };
    scav_rect const to{ l.z.state[beside] };
    REQUIRE(from.w > from.h);
    REQUIRE(to.y < (from.y + from.h));  // level with the bar
    REQUIRE((to.y + to.h) > from.y);
    scav_span const route{ l.r.route[branch] };
    REQUIRE(route.len >= 2);
    scav_point const first{ l.r.points[route.off] };
    scav_point const last{ l.r.points[route.off + route.len - 1] };
    CHECK(face_of(first, from) == 3);
    CHECK(capped_branches(l) == 0);
    CHECK(route.len == 3);  // one bend
    CHECK(face_of(last, to) < 2);
    int64_t along{ 0 };  // each axis's travel, summed
    for (uint32_t k = 0; (k + 1) < route.len; ++k) {
      scav_point const a{ l.r.points[route.off + k] };
      scav_point const b{ l.r.points[route.off + k + 1] };
      along += imax(a.x, b.x) - imin(a.x, b.x) + imax(a.y, b.y) - imin(a.y, b.y);
    }
    CHECK(along == (imax(first.x, last.x) - imin(first.x, last.x) + imax(first.y, last.y) -
                    imin(first.y, last.y)));
  }
}

namespace {

// True when `entered` lies at least as near as each of `others` to the face of `box` the
// route into `entered` crosses.
bool nearest_its_port(Laid const &l,
                      uint32_t box,
                      uint32_t entered,
                      std::initializer_list<uint32_t> others) {
  scav_rect const b{ l.z.state[box] };
  uint32_t into{ INVALID };
  for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
    if (l.c.transitions[t].dst.v == entered) { into = t; }
  }
  REQUIRE(into != INVALID);
  scav_span const route{ l.r.route[into] };
  auto const gap = [&](scav_point at, scav_rect const &r) {
    if (at.x == b.x) { return r.x - b.x; }
    if (at.x == (b.x + b.w)) { return (b.x + b.w) - (r.x + r.w); }
    if (at.y == b.y) { return r.y - b.y; }
    return (b.y + b.h) - (r.y + r.h);
  };
  for (uint32_t k = 0; k < route.len; ++k) {
    scav_point const at{ l.r.points[route.off + k] };
    if (!on_border(at, b)) { continue; }
    int32_t const near{ gap(at, l.z.state[entered]) };
    CAPTURE(at.x);
    CAPTURE(at.y);
    CAPTURE(near);
    return std::ranges::all_of(others,
                               [&](uint32_t o) { return near <= gap(at, l.z.state[o]); });
  }
  FAIL("the route never meets the composite's border");
  return false;
}

}  // namespace

TEST_CASE("gauntlet: a state entered only through a port sits at the port's end") {
  // `Outside -> Box/Resumed` enters `Box` through its trailing face; `Resumed`, joined to
  // nothing else, is the state nearest that face, with `Box`'s ranks across or down.
  for (scav_profile const &p : { readable(), compact() }) {
    for (bool const down : { false, true }) {
      CAPTURE(p.profile_id);
      CAPTURE(down);
      Chart const probe{ loaded("resumed.scav") };
      uint32_t const box{ state_named(probe, "Box") };
      REQUIRE(box != INVALID);
      SearchPins seed;
      for (uint32_t m = 0; m < probe.submachines.size(); ++m) {
        if (down && (probe.submachines[m].owner.v == box)) {
          seed.orients.push_back({ .frame = SubmachineId{ m } });
        }
      }
      Laid l;
      lay("resumed.scav", one_row(p), l, {}, &seed);
      uint32_t const resumed{ state_named(l.c, "Resumed") };
      uint32_t const first{ state_named(l.c, "First") };
      uint32_t const second{ state_named(l.c, "Second") };
      REQUIRE(resumed != INVALID);
      CHECK(nearest_its_port(l, box, resumed, { first, second }));
    }
  }
}

TEST_CASE("gauntlet: a cycle member entered through a port sits on the port's side") {
  // `Outside -> Box/Entered` enters the cycle `First -> Entered -> Third -> First` through
  // `Box`'s trailing face; `Entered` is the cycle member nearest that face.
  for (scav_profile const &p :
       { readable(), compact(), one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    CAPTURE(p.portfolio_m);
    Laid l;
    lay("ring.scav", p, l);
    uint32_t const box{ state_named(l.c, "Box") };
    uint32_t const entered{ state_named(l.c, "Entered") };
    uint32_t const first{ state_named(l.c, "First") };
    uint32_t const third{ state_named(l.c, "Third") };
    REQUIRE(entered != INVALID);
    CHECK(nearest_its_port(l, box, entered, { first, third }));
  }
}

namespace {

// A state's gap to the face of its frame its routes leave through, 0..3 as `face_of`, and
// whether that face is a rank border.
struct FaceGap {
  uint32_t face;
  int32_t gap;
  bool rank;
};

// Whether every transition of `st` joins it to a state outside its frame and all leave
// through one face of the frame; sets `out` where so.
bool faced(Laid const &l, uint32_t st, FaceGap &out) {
  uint32_t const m{ l.c.states[st].parent.v };
  scav_rect const f{ l.z.sub[m] };
  scav_rect const box{ l.z.state[st] };
  auto const outside = [&](scav_point at) {
    return (at.x < f.x) || (at.x > (f.x + f.w)) || (at.y < f.y) || (at.y > (f.y + f.h));
  };
  uint32_t face{ 4 };
  for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
    Transition const &tr{ l.c.transitions[t] };
    if ((tr.src.v != st) && (tr.dst.v != st)) { continue; }
    if (tr.src.v == tr.dst.v) { return false; }
    StateId const other{ (tr.src.v == st) ? tr.dst : tr.src };
    for (StateId at{ other }; at.v != INVALID;
         at = l.c.submachines[l.c.states[at.v].parent.v].owner) {
      if (l.c.states[at.v].parent.v == m) { return false; }
    }
    scav_span const route{ l.r.route[t] };
    if (route.len < 2) { return false; }
    // The first point outside the frame, walking from the end at `st`.
    uint32_t left_by{ 4 };
    for (uint32_t k = 0; (k < route.len) && (left_by == 4); ++k) {
      scav_point const at{
        l.r.points[route.off + ((tr.src.v == st) ? k : (route.len - 1 - k))]
      };
      if (!outside(at)) { continue; }
      if (at.x < f.x) { left_by = 0; }
      if (at.x > (f.x + f.w)) { left_by = 1; }
      if (at.y < f.y) { left_by = 2; }
      if (at.y > (f.y + f.h)) { left_by = 3; }
    }
    if ((left_by == 4) || ((face != 4) && (face != left_by))) { return false; }
    face = left_by;
  }
  if (face == 4) { return false; }
  std::array<int32_t, 4> const gaps{ box.x - f.x,
                                     (f.x + f.w) - (box.x + box.w),
                                     box.y - f.y,
                                     (f.y + f.h) - (box.y + box.h) };
  bool const down{ l.o.sub_down[m] != 0 };
  out = { .face = face, .gap = gaps[face], .rank = (down == (face >= 2)) };
  return true;
}

}  // namespace

TEST_CASE(
    "gauntlet: a state entered only across its frame's border sits against that face") {
  // `Resume`, `Last`, `Resumed` and `Reset` join only states outside their frames. Each
  // sits within `node_sep` of the frame face its route crosses, on either axis.
  using Named = std::pair<char const *, char const *>;
  for (auto const &[name, state] : { Named{ "history.scav", "Resume" },
                                     Named{ "concurrent.scav", "Last" },
                                     Named{ "grown.scav", "Last" },
                                     Named{ "resumed.scav", "Resumed" },
                                     Named{ "labelled.scav", "Reset" } }) {
    for (scav_profile const &p :
         { readable(), compact(), one_row(readable()), one_row(compact()) }) {
      CAPTURE(name);
      CAPTURE(p.profile_id);
      CAPTURE(p.portfolio_m);
      Laid l;
      lay(name, p, l);
      uint32_t const st{ state_named(l.c, state) };
      REQUIRE(st != INVALID);
      FaceGap g{};
      REQUIRE(faced(l, st, g));
      CAPTURE(g.face);
      CAPTURE(g.rank);
      CHECK(g.gap <= p.node_sep);
    }
  }
}

TEST_CASE("gauntlet: two children held to one face are packed against it, a line apart") {
  // `A` and `B` are each a component held to the face of `Box` their port is on. Each sits
  // against that face, the two ports are a line apart, and no route shares a run.
  for (scav_profile const &p : { one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("abreast.scav", p, l);
    SubmachineOrders laid;
    SizedLayout sized;
    SearchPins turned;
    TraceRecord t;
    trace_sink_set(&t);
    bool const ran{ layout_test_laid_ordering(l.c,
                                              l.g,
                                              {},
                                              p,
                                              search_row(p, l.tuple),
                                              l.pins,
                                              laid,
                                              sized,
                                              turned) };
    trace_sink_set(nullptr);
    REQUIRE(ran);
    std::vector<scav_port_slot> slots;
    for (char const *name : { "A", "B" }) {
      CAPTURE(name);
      uint32_t const st{ state_named(l.c, name) };
      REQUIRE(st != INVALID);
      TraceComponent last{ .state = INVALID };
      for (TraceEvent const &e : t.events()) {
        if ((e.kind == TraceKind::ComponentPacked) && (e.component.state == st)) {
          last = e.component;
        }
      }
      REQUIRE(last.state == st);
      CHECK(last.side != INVALID);
      CHECK(last.off == 0);
      FaceGap g{};
      REQUIRE(faced(l, st, g));
      CHECK(g.gap <= p.node_sep);
      uint32_t const into{ between(l.c, "Source", name) };
      REQUIRE(into != INVALID);
      REQUIRE(l.r.port[into].len == 1);
      slots.push_back(l.r.slots[l.r.port[into].off]);
    }
    if (slots[0].side == slots[1].side) {
      Wide const apart{ (slots[0].side < 2) ? (Wide{ slots[1].y } - slots[0].y)
                                            : (Wide{ slots[1].x } - slots[0].x) };
      CHECK(((apart < 0) ? -apart : apart) >= seat_pitch(p));
    }
    CostTerms const terms{ cost_terms(l.c, l.g, l.z, l.r, {}, p) };
    CHECK(terms.shared_run == 0);
    CHECK(terms.flush == 0);
    CHECK(cost_of(terms, p).t0_violations == 0);
  }
}

TEST_CASE("gauntlet: a label on the leg to the face puts rank_sep and its width between") {
  // `reset` labels the leg from `Box`'s leading face into `Reset`. The rank step there is
  // `rank_sep` plus the label's width, wider than `node_sep`.
  for (scav_profile const &p : { one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    int32_t const w{ 3 * p.font_size_grid };
    std::vector<scav_path_box> const boxes{
      label_boxes(loaded("labelled.scav"), w, p.font_size_grid)
    };
    scav_spaces s{};
    s.path_box = boxes.data();
    s.n_path_box = static_cast<uint32_t>(boxes.size());
    s.path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box));
    Laid l;
    lay("labelled.scav", p, l, s, nullptr);
    uint32_t const reset{ state_named(l.c, "Reset") };
    REQUIRE(reset != INVALID);
    FaceGap g{};
    REQUIRE(faced(l, reset, g));
    CHECK(g.rank);
    CHECK(g.gap == (p.rank_sep + w));
    CHECK(g.gap > p.node_sep);
  }
}

TEST_CASE("gauntlet: the trace names a component's face, and the packing that moved it") {
  // Row 0 packs `Reset` after the chain, off `Box`'s leading face. The frame packs again
  // with `Reset` first; its last `ComponentPacked` holds that face and touches it.
  for (scav_profile const &p : { one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("labelled.scav", p, l);
    uint32_t const reset{ state_named(l.c, "Reset") };
    REQUIRE(reset != INVALID);
    FaceGap g{};
    REQUIRE(faced(l, reset, g));
    SubmachineOrders laid;
    SizedLayout sized;
    SearchPins turned;
    TraceRecord t;
    trace_sink_set(&t);
    bool const ran{ layout_test_laid_ordering(l.c,
                                              l.g,
                                              {},
                                              p,
                                              search_row(p, l.tuple),
                                              l.pins,
                                              laid,
                                              sized,
                                              turned) };
    trace_sink_set(nullptr);
    REQUIRE(ran);
    uint32_t const m{ l.c.states[reset].parent.v };
    TraceComponent last{ .state = INVALID };
    for (TraceEvent const &e : t.events()) {
      if ((e.kind == TraceKind::ComponentPacked) && (e.frame == m) &&
          (e.component.state == reset)) {
        last = e.component;
      }
    }
    REQUIRE(last.state == reset);
    CHECK(last.side == g.face);
    CHECK(last.moved == 1);
    CHECK(last.off == 0);
    scav_rect const &f{ sized.sub[m] };
    std::array<bool, 4> const touches{ last.x == 0,
                                       (last.x + last.w) == f.w,
                                       last.y == 0,
                                       (last.y + last.h) == f.h };
    CHECK(touches[g.face]);
  }
}

TEST_CASE(
    "gauntlet: every state entered only across its frame's border, open ones counted" *
    doctest::test_suite("full")) {
  // Each such state sits within `node_sep` of its face but one: lanes widen the step
  // beside divider's `Spinning`.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    uint32_t open{ 0 };
    for (char const *name : GAUNTLET) {
      Laid l;
      lay(name, p, l);
      for (uint32_t st = 0; st < l.c.states.size(); ++st) {
        FaceGap g{};
        if ((l.c.states[st].live == 0) || !faced(l, st, g) || (g.gap <= p.node_sep)) {
          continue;
        }
        CAPTURE(name);
        CAPTURE(st);
        CHECK(std::string_view{ name } == "divider.scav");
        CHECK(chart_string(l.c, l.c.states[st].name) == "Spinning");
        ++open;
      }
    }
    CHECK(open == 1U);
  }
}

TEST_CASE("gauntlet: a held state with a route its frame reverses sits against its face") {
  // `Box` reverses `Held`'s route out, so both routes start on its leading face; `Held`
  // sits `box_clearance` from that face.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("reversed.scav", p, l);
    uint32_t const held{ state_named(l.c, "Held") };
    REQUIRE(held != INVALID);
    Span const espan{ l.o.sub_edges[l.c.states[held].parent.v] };
    uint32_t reversed{ 0 };
    for (uint32_t k = 0; k < espan.len; ++k) {
      reversed += l.o.edges[espan.off + k].reversed;
    }
    CHECK(reversed == 1U);
    FaceGap g{};
    REQUIRE(faced(l, held, g));
    CHECK(g.rank);
    CHECK(g.gap == box_clearance(p));
  }
}

namespace {

// The turns in transition `t`'s route, past points where it runs straight on.
uint32_t turns_of(Laid const &l, uint32_t t) {
  scav_span const route{ l.r.route[t] };
  uint32_t turns{ 0 };
  for (uint32_t k = 1; (k + 1) < route.len; ++k) {
    scav_point const a{ l.r.points[route.off + k - 1] };
    scav_point const b{ l.r.points[route.off + k] };
    scav_point const c{ l.r.points[route.off + k + 1] };
    turns += (orient(a, b, c) != 0) ? 1U : 0U;
  }
  return turns;
}

// `slid` with `Box`'s frame running down: `First` over `Second`, `Resume` on the face
// toward `Outside`.
SearchPins slid_seed() {
  Chart const probe{ loaded("slid.scav") };
  uint32_t const box{ state_named(probe, "Box") };
  REQUIRE(box != INVALID);
  SubmachineId const frame{ probe.submachine_ids[probe.states[box].submachines.off] };
  return { .orients = { { .frame = frame } } };
}

// Whether held state `st`'s centre lies within `far`'s span along the face of its frame
// its route crosses.
bool level_with(Laid const &l, uint32_t st, uint32_t far) {
  FaceGap g{};
  REQUIRE(faced(l, st, g));
  scav_rect const a{ l.z.state[st] };
  scav_rect const b{ l.z.state[far] };
  if (g.face < 2) {
    Wide const centre{ Wide{ a.y } + (a.h / 2) };
    return (centre >= b.y) && (centre <= (Wide{ b.y } + b.h));
  }
  Wide const centre{ Wide{ a.x } + (a.w / 2) };
  return (centre >= b.x) && (centre <= (Wide{ b.x } + b.w));
}

}  // namespace

TEST_CASE("gauntlet: a route end on a bar's short face is priced") {
  // `fork` with `Right` entering the join through its cap, against a drawing with every
  // bar end on a long face.
  SearchPins const capped_pins{
    .reverses = { { .trans = TransId{ 0 }, .leg = 0 } },
    .ends = { { .trans = TransId{ 7 }, .leg = 0, .end = 0, .face = 3 } },
    .orients = { { .frame = SubmachineId{ 0 } } },
  };
  SearchPins const open_pins{
    .ranks = { { .state = StateId{ 2 }, .rank = 2 } },
    .ends = { { .trans = TransId{ 2 }, .leg = 0, .end = 0, .face = 3 },
              { .trans = TransId{ 0 }, .leg = 0, .end = 1, .face = 0 } },
    .orients = { { .frame = SubmachineId{ 0 } } },
  };
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid capped;
    lay("fork.scav", one_row(p), capped, {}, &capped_pins);
    Laid open;
    lay("fork.scav", one_row(p), open, {}, &open_pins);
    REQUIRE(capped_branches(capped) == 1);
    REQUIRE(capped_branches(open) == 0);
    uint32_t turns{ 0 };
    for (uint32_t t = 0; t < capped.c.transitions.size(); ++t) {
      turns += turns_of(capped, t);
    }
    CostTerms const terms{ cost_columns(capped.c, capped.g, p) };
    CHECK(terms.bends == turns);
    CHECK(terms.bar_caps == 1);
    CHECK(cost_less(cost_of(cost_columns(open.c, open.g, p), p), cost_of(terms, p)));
  }
}

TEST_CASE("gauntlet: a state held to a face sits level with the state its route leaves") {
  // `Resume` slides along the face its route enters until it is level with the state the
  // route comes from, and the route runs straight.
  struct Held {
    char const *chart, *held, *far;
    bool seeded;
  };
  for (Held const &h :
       { Held{ .chart = "slid.scav", .held = "Resume", .far = "Outside", .seeded = true },
         Held{ .chart = "slid.scav", .held = "Resume", .far = "Outside", .seeded = false },
         Held{ .chart = "restored.scav",
               .held = "Resume",
               .far = "Away",
               .seeded = false } }) {
    for (scav_profile const &p :
         h.seeded ? std::vector{ one_row(readable()), one_row(compact()) }
                  : std::vector{ readable(), compact() }) {
      CAPTURE(h.chart);
      CAPTURE(h.seeded);
      CAPTURE(p.profile_id);
      Laid l;
      if (h.seeded) {
        SearchPins const seed{ slid_seed() };
        lay(h.chart, p, l, {}, &seed);
      } else {
        lay(h.chart, p, l);
      }
      uint32_t const st{ state_named(l.c, h.held) };
      uint32_t const far{ state_named(l.c, h.far) };
      uint32_t const t{ between(l.c, h.far, h.held) };
      REQUIRE(t != INVALID);
      CHECK(level_with(l, st, far));
      CHECK(turns_of(l, t) == 0);
    }
  }
}

TEST_CASE("gauntlet: the trace gives a held state's port, its free run and its far end") {
  // `Resume`'s port starts at the top of `Box`'s right face, above `Outside`, and moves
  // the least way that puts it level with `Outside`, inside the free run.
  SearchPins const seed{ slid_seed() };
  for (scav_profile const &p : { one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("slid.scav", p, l, {}, &seed);
    uint32_t const resume{ state_named(l.c, "Resume") };
    uint32_t const outside{ state_named(l.c, "Outside") };
    SubmachineOrders laid;
    SizedLayout sized;
    SearchPins turned;
    TraceRecord t;
    trace_sink_set(&t);
    bool const ran{ layout_test_laid_ordering(l.c,
                                              l.g,
                                              {},
                                              p,
                                              search_row(p, l.tuple),
                                              l.pins,
                                              laid,
                                              sized,
                                              turned) };
    trace_sink_set(nullptr);
    REQUIRE(ran);
    TraceSlide last{ .state = INVALID };
    for (TraceEvent const &e : t.events()) {
      if ((e.kind == TraceKind::ComponentSlid) && (e.slide.state == resume)) {
        last = e.slide;
      }
    }
    REQUIRE(last.state == resume);
    CHECK(last.side == 1);
    scav_rect const &box{ sized.state[resume] };
    scav_rect const &far{ sized.state[outside] };
    CHECK(far.y < last.far_lo);
    CHECK(last.far_lo < last.far_hi);
    CHECK(last.far_hi < (far.y + far.h));
    CHECK(last.at < last.far_lo);
    CHECK(last.to == last.far_lo);
    CHECK(last.to == (box.y + (box.h / 2)));
    CHECK(last.lo <= last.to);
    CHECK(last.to <= last.hi);
  }
}

TEST_CASE("gauntlet: two arrivals along one side of a composite never share a run") {
  // `Right -> Box/Upper` and `Left -> Box/Lower`, both ports pinned to `Box`'s right face.
  for (scav_profile const &p : { one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    Laid bare;
    lay("side.scav", p, bare);
    uint32_t const box{ state_named(bare.c, "Box") };
    uint32_t const upper{ state_named(bare.c, "Upper") };
    REQUIRE(upper != INVALID);
    SearchPins seed;
    std::vector<uint32_t> in;
    for (uint32_t t = 0; t < bare.c.transitions.size(); ++t) {
      Transition const &tr{ bare.c.transitions[t] };
      if (!ancestor(bare.c, StateId{ box }, tr.dst) || (tr.src.v == upper)) { continue; }
      seed.ends.push_back({ .trans = TransId{ t }, .leg = 1, .end = 0, .face = 1 });
      in.push_back(t);
    }
    REQUIRE(in.size() == 2);
    Laid l;
    lay("side.scav", p, l, {}, &seed);
    scav_rect const frame{ l.z.state[box] };
    for (uint32_t const t : in) {
      scav_span const r{ l.r.route[t] };
      bool ported{ false };  // a point on `Box`'s right face
      for (uint32_t k = 0; k < r.len; ++k) {
        scav_point const at{ l.r.points[r.off + k] };
        ported = ported || (on_border(at, frame) && (at.x == (frame.x + frame.w)));
      }
      CHECK(ported);
    }
    scav_span const a{ l.r.route[in[0]] };
    scav_span const b{ l.r.route[in[1]] };
    Wide shared{ 0 };
    for (uint32_t i = 0; (i + 1) < a.len; ++i) {
      for (uint32_t j = 0; (j + 1) < b.len; ++j) {
        shared += run_shared(l.r.points[a.off + i],
                             l.r.points[a.off + i + 1],
                             l.r.points[b.off + j],
                             l.r.points[b.off + j + 1]);
      }
    }
    CHECK(shared == 0);
    CHECK(cost_terms(l.c, l.g, l.z, l.r, {}, p).shared_run == 0);
  }
}

namespace {

// Transition `t`'s route against state `st`'s box, as the runs it makes inside (`I`) and
// outside (`O`); an end at `st` itself counts as inside.
std::string runs_against(Laid const &l, uint32_t t, uint32_t st) {
  scav_rect const &box{ l.z.state[st] };
  scav_span const route{ l.r.route[t] };
  Transition const &tr{ l.c.transitions[t] };
  std::string out;
  auto const add = [&out](char side) {
    if ((side != 'B') && (out.empty() || (out.back() != side))) { out += side; }
  };
  Wide const x0{ Wide{ box.x } * 2 };
  Wide const y0{ Wide{ box.y } * 2 };
  Wide const x1{ (Wide{ box.x } + box.w) * 2 };
  Wide const y1{ (Wide{ box.y } + box.h) * 2 };
  auto const side_of = [&](Wide x2, Wide y2) {  // doubled coordinates; `B` on the border
    if ((x2 > x0) && (x2 < x1) && (y2 > y0) && (y2 < y1)) { return 'I'; }
    if ((x2 < x0) || (x2 > x1) || (y2 < y0) || (y2 > y1)) { return 'O'; }
    return 'B';
  };
  if (tr.src.v == st) { add('I'); }
  for (uint32_t k = 0; k < route.len; ++k) {
    scav_point const a{ l.r.points[route.off + k] };
    add(side_of(Wide{ a.x } * 2, Wide{ a.y } * 2));
    if ((k + 1) == route.len) { break; }
    scav_point const b{ l.r.points[route.off + k + 1] };
    add(side_of(Wide{ a.x } + b.x, Wide{ a.y } + b.y));
  }
  if (tr.dst.v == st) { add('I'); }
  return out;
}

// True when transition `t`'s route enters the gap between two live regions of state `st`.
bool crosses_divider(Laid const &l, uint32_t t, uint32_t st) {
  scav_rect const &box{ l.z.state[st] };
  scav_span const route{ l.r.route[t] };
  Span const subs{ l.c.states[st].submachines };
  for (uint32_t i = 0; i < subs.len; ++i) {
    for (uint32_t j = 0; j < subs.len; ++j) {
      uint32_t const m{ l.c.submachine_ids[subs.off + i].v };
      uint32_t const o{ l.c.submachine_ids[subs.off + j].v };
      if ((m == o) || (l.c.submachines[m].live == 0) || (l.c.submachines[o].live == 0)) {
        continue;
      }
      scav_rect const &a{ l.z.sub[m] };
      scav_rect const &b{ l.z.sub[o] };
      scav_rect gap{};
      if (b.x >= (a.x + a.w)) {
        gap = { .x = a.x + a.w, .y = box.y, .w = b.x - (a.x + a.w), .h = box.h };
      } else if (b.y >= (a.y + a.h)) {
        gap = { .x = box.x, .y = a.y + a.h, .w = box.w, .h = b.y - (a.y + a.h) };
      } else {
        continue;
      }
      for (uint32_t k = 0; (k + 1) < route.len; ++k) {
        scav_point const p{ l.r.points[route.off + k] };
        scav_point const q{ l.r.points[route.off + k + 1] };
        if ((imin(p.x, q.x) < (gap.x + gap.w)) && (imax(p.x, q.x) > gap.x) &&
            (imin(p.y, q.y) < (gap.y + gap.h)) && (imax(p.y, q.y) > gap.y)) {
          return true;
        }
      }
    }
  }
  return false;
}

// How far transition `t`'s route reaches outside state `st`'s box.
int32_t reach_outside(Laid const &l, uint32_t t, uint32_t st) {
  scav_rect const &box{ l.z.state[st] };
  scav_span const route{ l.r.route[t] };
  int32_t out{ 0 };
  for (uint32_t k = 0; k < route.len; ++k) {
    scav_point const a{ l.r.points[route.off + k] };
    out = imax(out,
               imax(imax(box.x - a.x, a.x - (box.x + box.w)),
                    imax(box.y - a.y, a.y - (box.y + box.h))));
  }
  return out;
}

// True when transition `t` leaves state `st` and comes back through one face: an end at
// `st` and one port on its border, or two ports on one face of it.
bool off_one_face(Laid const &l, uint32_t t, uint32_t st) {
  scav_rect const &box{ l.z.state[st] };
  scav_span const ports{ l.r.port[t] };
  std::vector<uint32_t> sides;
  for (uint32_t k = 0; k < ports.len; ++k) {
    scav_port_slot const &slot{ l.r.slots[ports.off + k] };
    if (on_border({ .x = slot.x, .y = slot.y }, box)) { sides.push_back(slot.side); }
  }
  Transition const &tr{ l.c.transitions[t] };
  bool const own{ (tr.src.v == st) || (tr.dst.v == st) };
  return (own && (sides.size() == 1)) || ((sides.size() == 2) && (sides[0] == sides[1]));
}

struct OutAndBack {
  char const *chart;
  char const *state;  // the composite the external route leaves and re-enters
  char const *src;
  char const *dst;
  TransKind inside;  // the kind that keeps the route inside `state`
};

constexpr std::array OUT_AND_BACK{
  OutAndBack{ .chart = "reentry.scav",
              .state = "Outer",
              .src = "Outer",
              .dst = "Other",
              .inside = TransKind::Internal },
  OutAndBack{ .chart = "rebound.scav",
              .state = "Outer",
              .src = "Other",
              .dst = "Outer",
              .inside = TransKind::Default },
  OutAndBack{ .chart = "detour.scav",
              .state = "Outer",
              .src = "A",
              .dst = "B",
              .inside = TransKind::Default },
  OutAndBack{ .chart = "bypass.scav",
              .state = "Outer",
              .src = "A",
              .dst = "B",
              .inside = TransKind::Default },
  OutAndBack{ .chart = "headed.scav",
              .state = "Box",
              .src = "Idle",
              .dst = "Work",
              .inside = TransKind::Default },
};

// `name`'s space requests: a two-line header on every normal state.
std::vector<scav_box_space> headers_on(char const *name, scav_profile const &p) {
  Chart const probe{ loaded(name) };
  std::vector<scav_box_space> rows(probe.states.size());
  for (uint32_t st = 0; st < probe.states.size(); ++st) {
    if (probe.states[st].kind == StateKind::Normal) {
      rows[st].h_before = 2 * p.font_size_grid;
    }
  }
  return rows;
}

}  // namespace

TEST_CASE(
    "gauntlet: an external route out of a machine leaves its composite and returns") {
  // Out across the border and back; the inside kind stays in. Tier 0 is zero; no band,
  // divider or own leg is crossed; a loop off one face reaches `2 * pad`.
  for (OutAndBack const &shape : OUT_AND_BACK) {
    for (scav_profile const &p : { readable(), compact() }) {
      std::string const chart{ shape.chart };
      CAPTURE(chart);
      CAPTURE(p.profile_id);
      Laid out;
      lay(shape.chart, p, out);
      uint32_t const st{ state_named(out.c, shape.state) };
      uint32_t const t{ between(out.c, shape.src, shape.dst) };
      REQUIRE(st != INVALID);
      REQUIRE(t != INVALID);
      CHECK(out.c.transitions[t].kind == TransKind::External);
      CHECK(runs_against(out, t, st) == "IOI");
      CostTerms const terms{ cost_columns(out.c, out.g, p) };
      CHECK(cost_of(terms, p).t0_violations == 0);
      CHECK(terms.self_crossing == 0);
      CHECK_FALSE(crosses_divider(out, t, st));
      if (off_one_face(out, t, st)) { CHECK(reach_outside(out, t, st) >= (2 * p.pad)); }

      Laid in;
      lay(shape.chart, p, in, {}, nullptr, shape.inside);
      CHECK(runs_against(in, t, st) == "I");
      CHECK(cost_of(cost_columns(in.c, in.g, p), p).t0_violations == 0);

      std::vector<scav_box_space> const rows{ headers_on(shape.chart, p) };
      scav_spaces const s{ spaces_of(rows) };
      Laid headed;
      lay(shape.chart, p, headed, s, nullptr);
      CHECK_FALSE(any_band_entered(headed));
      CHECK(runs_against(headed, t, st) == "IOI");
      CHECK(cost_of(cost_terms(headed.c, headed.g, headed.z, headed.r, s, p), p)
                .t0_violations == 0);
      CHECK_FALSE(crosses_divider(headed, t, st));
      if (off_one_face(headed, t, st)) {
        CHECK(reach_outside(headed, t, st) >= (2 * p.pad));
      }
    }
  }
}

TEST_CASE(
    "gauntlet: unsearched, an external route enters a region through its own share") {
  // Row 0 unsearched lays `detour`'s regions side by side; the facing pass keeps each port
  // off a face toward the sibling region.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("detour.scav", one_row(p), l, {}, nullptr);
    uint32_t const st{ state_named(l.c, "Outer") };
    uint32_t const t{ between(l.c, "A", "B") };
    REQUIRE(st != INVALID);
    REQUIRE(t != INVALID);
    CHECK_FALSE(crosses_divider(l, t, st));
    CHECK(runs_against(l, t, st) == "IOI");
    CHECK(cost_of(cost_columns(l.c, l.g, one_row(p)), p).t0_violations == 0);
  }
}

TEST_CASE(
    "gauntlet: unsearched, a route from outside enters a region through its own share") {
  // The root turned to run down puts `X` over `Outer`, whose regions stack; `B`'s region
  // lies under `A`'s, so its port keeps off its top border.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    SearchPins const seed{ .orients = { { .frame = SubmachineId{ 0 } } } };
    Laid l;
    lay("flank.scav", one_row(p), l, {}, &seed);
    uint32_t const st{ state_named(l.c, "Outer") };
    uint32_t const t{ between(l.c, "X", "B") };
    REQUIRE(st != INVALID);
    REQUIRE(t != INVALID);
    CHECK_FALSE(crosses_divider(l, t, st));
    CostTerms const terms{ cost_columns(l.c, l.g, one_row(p)) };
    CHECK(terms.through_region == 0);
    CHECK(cost_of(terms, p).t0_violations == 0);
  }
}

TEST_CASE("gauntlet: unsearched, an external route out of a machine crosses no own leg") {
  for (OutAndBack const &shape : OUT_AND_BACK) {
    for (scav_profile const &p : { readable(), compact() }) {
      std::string const chart{ shape.chart };
      CAPTURE(chart);
      CAPTURE(p.profile_id);
      Laid l;
      lay(shape.chart, one_row(p), l, {}, nullptr);
      CHECK(cost_columns(l.c, l.g, one_row(p)).self_crossing == 0);
    }
  }
}

namespace {

// Pairs of transition `t`'s non-adjacent route segments that cross.
uint32_t knots_of(Laid const &l, uint32_t t) {
  scav_span const route{ l.r.route[t] };
  uint32_t knots{ 0 };
  for (uint32_t i = 0; (i + 1) < route.len; ++i) {
    for (uint32_t j = i + 2; (j + 1) < route.len; ++j) {
      if (crosses(l.r.points[route.off + i],
                  l.r.points[route.off + i + 1],
                  l.r.points[route.off + j],
                  l.r.points[route.off + j + 1])) {
        ++knots;
      }
    }
  }
  return knots;
}

// `chart` unsearched at `readable` under `seed`, its `src -> dst` index in `t`.
void lay_pinned(char const *chart,
                char const *src,
                char const *dst,
                SearchPins seed,
                Laid &l,
                uint32_t &t) {
  t = between(loaded(chart), src, dst);
  REQUIRE(t != INVALID);
  for (EndPin &pin : seed.ends) { pin.trans = TransId{ t }; }
  lay(chart, one_row(readable()), l, {}, &seed);
}

}  // namespace

TEST_CASE("gauntlet: pinned where the bumpers close the way round, a route goes round") {
  // `A` fills `Outer`'s top right corner: its leg down to the bottom leaves the way back
  // in on the right narrower than the bumpers, so the route takes it without them.
  Laid l;
  uint32_t t{ INVALID };
  lay_pinned("bypass.scav",
             "A",
             "B",
             { .ends = { { .leg = 0, .end = 1, .face = 3 },
                         { .leg = 2, .end = 0, .face = 1 },
                         { .leg = 3, .end = 0, .face = 1 } },
               .orients = { { .frame = SubmachineId{ 2 } } } },
             l,
             t);
  CHECK(knots_of(l, t) == 0);
  CHECK(cost_columns(l.c, l.g, one_row(readable())).self_crossing == 0);
}

TEST_CASE(
    "gauntlet: pinned out the bottom and back in on the left, a route rounds its leg") {
  // `headed`'s way back in to `Busy` goes round `Idle` rather than across the leg from
  // `Idle` down to `Box`'s bottom.
  Laid l;
  uint32_t t{ INVALID };
  lay_pinned(
      "headed.scav",
      "Idle",
      "Work",
      { .ends = { { .leg = 0, .end = 1, .face = 3 }, { .leg = 2, .end = 0, .face = 0 } } },
      l,
      t);
  CHECK(knots_of(l, t) == 0);
  CHECK(l.r.failed[t] == 0);
}

namespace {

// Segments of every route nearer than `p.pad` to the border of a live state they run
// along.
uint32_t near_borders(Laid const &l, scav_profile const &p) {
  std::vector<uint32_t> const live{ live_of(l.c) };
  uint32_t near{ 0 };
  for (scav_span const &route : l.r.route) {
    for (uint32_t k = 0; (k + 1) < route.len; ++k) {
      for (uint32_t const st : live) {
        near += along_border(l.r.points[route.off + k],
                             l.r.points[route.off + k + 1],
                             l.z.state[st],
                             p.pad - 1)
                    ? 1U
                    : 0U;
      }
    }
  }
  return near;
}

// `name` laid out unsearched with the arrival of `src -> dst`'s second leg held to its
// target's bottom face; `t` is that transition.
void lay_bottom_arrival(char const *name,
                        std::string_view src,
                        std::string_view dst,
                        scav_profile const &p,
                        Laid &l,
                        uint32_t &t) {
  Chart const probe{ loaded(name) };
  t = between(probe, src, dst);
  REQUIRE(t != INVALID);
  SearchPins const seed{ .ends = {
                             { .trans = TransId{ t }, .leg = 1, .end = 1, .face = 3 } } };
  lay(name, one_row(p), l, {}, &seed);
}

// The x of each vertical segment of route `t` whose run overlaps `box`'s height.
std::vector<int32_t> uprights_beside(Laid const &l, uint32_t t, scav_rect const &box) {
  std::vector<int32_t> xs;
  scav_span const route{ l.r.route[t] };
  for (uint32_t k = 0; (k + 1) < route.len; ++k) {
    scav_point const a{ l.r.points[route.off + k] };
    scav_point const b{ l.r.points[route.off + k + 1] };
    if ((a.x == b.x) && (a.y != b.y) && (imin(a.y, b.y) < (box.y + box.h)) &&
        (imax(a.y, b.y) > box.y)) {
      xs.push_back(a.x);
    }
  }
  return xs;
}

}  // namespace

TEST_CASE(
    "gauntlet: a route out of a composite's port runs along its border a pad off it") {
  // `leave` turns down past Box's right border into Below's bottom face: its runs beside
  // that border are a pad off it, and no route is nearer a border it runs along.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    uint32_t t{ INVALID };
    lay_bottom_arrival("outside.scav", "Inside", "Below", p, l, t);
    scav_rect const box{ l.z.state[state_named(l.c, "Box")] };
    uint32_t beside{ 0 };
    for (int32_t const x : uprights_beside(l, t, box)) {
      if (x <= (box.x + box.w)) { continue; }
      ++beside;
      CHECK((x - (box.x + box.w)) >= p.pad);
    }
    CHECK(beside >= 1U);
    CHECK(near_borders(l, p) == 0U);
  }
}

TEST_CASE("gauntlet: a route inside a composite runs along its border a pad off it") {
  // `enter` turns down inside Box's left border to Top's bottom face: its run beside that
  // border is a pad inside it, and no route is nearer a border it runs along.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    uint32_t t{ INVALID };
    lay_bottom_arrival("inside.scav", "Outside", "Top", p, l, t);
    scav_rect const box{ l.z.state[state_named(l.c, "Box")] };
    scav_rect const top{ l.z.state[state_named(l.c, "Top")] };
    uint32_t beside{ 0 };
    for (int32_t const x : uprights_beside(l, t, box)) {
      if ((x <= box.x) || (x >= top.x)) { continue; }
      ++beside;
      CHECK((x - box.x) >= p.pad);
    }
    CHECK(beside >= 1U);
    CHECK(near_borders(l, p) == 0U);
  }
}

TEST_CASE(
    "gauntlet: a route between two nested composites' borders keeps a pad from each") {
  // `enter` runs down between Box's left border and Inner's to Inner's bottom face, a pad
  // off each, and no route is nearer a border it runs along.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    uint32_t t{ INVALID };
    lay_bottom_arrival("between.scav", "Outside", "Inner", p, l, t);
    uint32_t const nested{ state_named(l.c, "Inner") };
    REQUIRE(l.c.states[nested].submachines.len == 1);
    scav_rect const box{ l.z.state[state_named(l.c, "Box")] };
    scav_rect const inner{ l.z.state[nested] };
    uint32_t beside{ 0 };
    for (int32_t const x : uprights_beside(l, t, inner)) {
      if ((x <= box.x) || (x >= inner.x)) { continue; }
      ++beside;
      CHECK((x - box.x) >= p.pad);
      CHECK((inner.x - x) >= p.pad);
    }
    CHECK(beside >= 1U);
    CHECK(near_borders(l, p) == 0U);
  }
}

namespace {

// The divider between sibling regions `a` and `b` as the builder draws it: vertical where
// they sit side by side, else horizontal. `lo` and `hi` are the gap's faces across it,
// `a_lo` is set where `a` lies on the `lo` side, and `along_lo` to `along_hi` is the span
// both regions share along it.
struct Divider {
  bool vertical{ true };
  bool a_lo{ true };
  int32_t line{ 0 };
  int32_t lo{ 0 }, hi{ 0 };
  int32_t along_lo{ 0 }, along_hi{ 0 };
};

// False where `a` and `b` overlap on both axes.
bool divider_of(scav_rect const &a, scav_rect const &b, Divider &out) {
  bool const beside{ ((a.x + a.w) <= b.x) || ((b.x + b.w) <= a.x) };
  bool const stacked{ ((a.y + a.h) <= b.y) || ((b.y + b.h) <= a.y) };
  if (!beside && !stacked) { return false; }
  out.vertical = beside;
  int32_t const a_lo{ beside ? a.x : a.y };
  int32_t const a_hi{ a_lo + (beside ? a.w : a.h) };
  int32_t const b_lo{ beside ? b.x : b.y };
  int32_t const b_hi{ b_lo + (beside ? b.w : b.h) };
  out.a_lo = a_hi <= b_lo;
  out.lo = out.a_lo ? a_hi : b_hi;
  out.hi = out.a_lo ? b_lo : a_lo;
  out.line = out.lo + ((out.hi - out.lo) / 2);
  out.along_lo = beside ? imax(a.y, b.y) : imax(a.x, b.x);
  out.along_hi = beside ? imin(a.y + a.h, b.y + b.h) : imin(a.x + a.w, b.x + b.w);
  return true;
}

int32_t across(Divider const &d, scav_point at) { return d.vertical ? at.x : at.y; }

int32_t along(Divider const &d, scav_point at) { return d.vertical ? at.y : at.x; }

// The regions holding transition `t`'s source and target where they are two sibling
// regions of one state and `t` is not external; false for any other transition.
bool sibling_regions(Laid const &l, uint32_t t, uint32_t &from, uint32_t &to) {
  Transition const &tr{ l.c.transitions[t] };
  CommonAncestor const &lca{ l.g.trans_common[t] };
  if ((tr.live == 0) || (tr.kind == TransKind::External) || (lca.state.v == INVALID) ||
      (lca.child[0].v == INVALID) || (lca.child[1].v == INVALID)) {
    return false;
  }
  from = l.c.states[lca.child[0].v].parent.v;
  to = l.c.states[lca.child[1].v].parent.v;
  return (from != to) && (l.c.submachines[from].owner == lca.state) &&
         (l.c.submachines[to].owner == lca.state);
}

// Whether leg `a`-`b` comes nearer `d` than its gap's faces and `band` either side of the
// divider, along the span both regions share.
bool meets_gap(Divider const &d, int32_t band, scav_point a, scav_point b) {
  return (imax(across(d, a), across(d, b)) > imin(d.lo, d.line - band)) &&
         (imin(across(d, a), across(d, b)) < imax(d.hi, d.line + band)) &&
         (imax(along(d, a), along(d, b)) >= d.along_lo) &&
         (imin(along(d, a), along(d, b)) <= d.along_hi);
}

// Whether route `t` crosses `d` from its source region's side in one straight leg square
// to it: the legs nearer than a gap face and a `band` are one run at one height `at`,
// which starts and ends that far off or at the route's own ends.
bool crosses_square(Laid const &l,
                    uint32_t t,
                    Divider const &d,
                    int32_t band,
                    int32_t &at) {
  scav_span const route{ l.r.route[t] };
  std::vector<uint32_t> legs;
  for (uint32_t k = 0; (k + 1) < route.len; ++k) {
    if (meets_gap(d, band, l.r.points[route.off + k], l.r.points[route.off + k + 1])) {
      legs.push_back(k);
    }
  }
  if (legs.empty() || ((legs.back() - legs.front() + 1) != legs.size())) { return false; }
  scav_point const first{ l.r.points[route.off + legs.front()] };
  scav_point const last{ l.r.points[route.off + legs.back() + 1] };
  at = along(d, first);
  for (uint32_t const k : legs) {
    if ((along(d, l.r.points[route.off + k]) != at) ||
        (along(d, l.r.points[route.off + k + 1]) != at)) {
      return false;
    }
  }
  bool const starts{ legs.front() == 0 };
  bool const ends{ (legs.back() + 2) == route.len };
  int32_t const from{ across(d, first) };
  int32_t const to{ across(d, last) };
  int32_t const near{ imin(d.lo, d.line - band) };
  int32_t const far{ imax(d.hi, d.line + band) };
  bool const left{ d.a_lo ? ((from <= near) || starts) : ((from >= far) || starts) };
  bool const reached{ d.a_lo ? ((to >= far) || ends) : ((to <= near) || ends) };
  return left && reached;
}

// Whether `at` lies on route `t`, at a vertex or along a leg.
bool on_route(Laid const &l, uint32_t t, scav_point at) {
  scav_span const route{ l.r.route[t] };
  for (uint32_t k = 0; (k + 1) < route.len; ++k) {
    scav_point const a{ l.r.points[route.off + k] };
    scav_point const b{ l.r.points[route.off + k + 1] };
    if ((at.x >= imin(a.x, b.x)) && (at.x <= imax(a.x, b.x)) && (at.y >= imin(a.y, b.y)) &&
        (at.y <= imax(a.y, b.y))) {
      return true;
    }
  }
  return false;
}

// Every divider between two live sibling regions with no third region in their gap.
std::vector<Divider> dividers_of(Laid const &l) {
  std::vector<Divider> out;
  for (uint32_t st = 0; st < l.c.states.size(); ++st) {
    Span const subs{ l.c.states[st].submachines };
    if ((l.c.states[st].live == 0) || (subs.len < 2)) { continue; }
    for (uint32_t i = 0; i < subs.len; ++i) {
      for (uint32_t j = i + 1; j < subs.len; ++j) {
        uint32_t const a{ l.c.submachine_ids[subs.off + i].v };
        uint32_t const b{ l.c.submachine_ids[subs.off + j].v };
        Divider d;
        if ((l.c.submachines[a].live == 0) || (l.c.submachines[b].live == 0) ||
            !divider_of(l.z.sub[a], l.z.sub[b], d) || (d.along_hi <= d.along_lo)) {
          continue;
        }
        scav_rect const gap{ d.vertical ? scav_rect{ .x = d.lo,
                                                     .y = d.along_lo,
                                                     .w = d.hi - d.lo,
                                                     .h = d.along_hi - d.along_lo }
                                        : scav_rect{ .x = d.along_lo,
                                                     .y = d.lo,
                                                     .w = d.along_hi - d.along_lo,
                                                     .h = d.hi - d.lo } };
        bool clear{ true };
        for (uint32_t k = 0; k < subs.len; ++k) {
          uint32_t const m{ l.c.submachine_ids[subs.off + k].v };
          clear = clear && ((m == a) || (m == b) || (l.c.submachines[m].live == 0) ||
                            !overlaps(gap, l.z.sub[m]));
        }
        if (clear) { out.push_back(d); }
      }
    }
  }
  return out;
}

// Legs of every route that run along a divider strictly inside its gap.
uint32_t gap_runs(Laid const &l) {
  uint32_t runs{ 0 };
  for (Divider const &d : dividers_of(l)) {
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      scav_span const route{ l.r.route[t] };
      for (uint32_t k = 0; (k + 1) < route.len; ++k) {
        scav_point const a{ l.r.points[route.off + k] };
        scav_point const b{ l.r.points[route.off + k + 1] };
        bool const parallel{ (across(d, a) == across(d, b)) &&
                             (along(d, a) != along(d, b)) };
        if (parallel && (across(d, a) > d.lo) && (across(d, a) < d.hi) &&
            (imax(along(d, a), along(d, b)) > d.along_lo) &&
            (imin(along(d, a), along(d, b)) < d.along_hi)) {
          ++runs;
        }
      }
    }
  }
  return runs;
}

// Route `t`'s points as text, for a failure's context.
std::string route_text(Laid const &l, uint32_t t) {
  std::string out;
  scav_span const route{ l.r.route[t] };
  for (uint32_t k = 0; k < route.len; ++k) {
    scav_point const at{ l.r.points[route.off + k] };
    out += "(" + std::to_string(at.x) + "," + std::to_string(at.y) + ")";
  }
  return out;
}

// Checks each transition between two sibling regions: it crosses their divider once,
// square to it, with one port slot on the divider at the crossing and every slot on its
// route. Returns the crossing heights, keyed by transition.
std::map<uint32_t, int32_t> check_crossings(Laid const &l, scav_profile const &p) {
  std::map<uint32_t, int32_t> heights;
  for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
    uint32_t from{ INVALID };
    uint32_t to{ INVALID };
    if (!sibling_regions(l, t, from, to)) { continue; }
    std::string const drawn{ route_text(l, t) };
    CAPTURE(t);
    CAPTURE(drawn);
    Divider d;
    REQUIRE(divider_of(l.z.sub[from], l.z.sub[to], d));
    CAPTURE(d.lo);
    CAPTURE(d.hi);
    int32_t at{ 0 };
    CHECK(crosses_square(l, t, d, border_band(p), at));
    heights[t] = at;
    scav_span const slots{ l.r.port[t] };
    uint32_t on_divider{ 0 };
    for (uint32_t k = 0; k < slots.len; ++k) {
      scav_port_slot const &slot{ l.r.slots[slots.off + k] };
      scav_point const pt{ .x = slot.x, .y = slot.y };
      CAPTURE(k);
      CHECK(on_route(l, t, pt));
      on_divider += ((across(d, pt) == d.line) && (along(d, pt) == at)) ? 1U : 0U;
    }
    CHECK(on_divider == 1);
  }
  return heights;
}

// Lays `name` out at row 0 and shipped, at both profiles, and checks every crossing; the
// row-0 drawing sets its two regions side by side, or stacked.
void crossed_both_ways(char const *name, bool side_by_side) {
  for (scav_profile const &p : { readable(), compact() }) {
    for (bool const row_zero : { true, false }) {
      CAPTURE(p.profile_id);
      CAPTURE(row_zero);
      Laid l;
      lay(name, row_zero ? one_row(p) : p, l);
      uint32_t const running{ state_named(l.c, "Running") };
      REQUIRE(running != INVALID);
      Span const subs{ l.c.states[running].submachines };
      REQUIRE(subs.len == 2);
      Divider d;
      REQUIRE(divider_of(l.z.sub[l.c.submachine_ids[subs.off].v],
                         l.z.sub[l.c.submachine_ids[subs.off + 1].v],
                         d));
      if (row_zero) { REQUIRE(d.vertical == side_by_side); }
      std::map<uint32_t, int32_t> const heights{ check_crossings(l, p) };
      CHECK(heights.size() == 4);
      // Crossings of one divider keep a line of text apart.
      for (auto const &[t, at] : heights) {
        for (auto const &[u, other] : heights) {
          if (u <= t) { continue; }
          CAPTURE(t);
          CAPTURE(u);
          CHECK((imax(at, other) - imin(at, other)) >= seat_pitch(p));
        }
      }
      CHECK(gap_runs(l) == 0);
    }
  }
}

}  // namespace

TEST_CASE(
    "gauntlet: regions side by side are crossed square, both ways and three abreast") {
  crossed_both_ways("divider.scav", true);
}

TEST_CASE("gauntlet: regions one above the other are crossed square, both ways") {
  crossed_both_ways("stacked.scav", false);
}

TEST_CASE("gauntlet: two routes out of one state cross a divider a line of text apart") {
  // `parted` at row 0: both routes leave `Spinning` downward and cross the divider below.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("parted.scav", one_row(p), l);
    std::map<uint32_t, int32_t> const heights{ check_crossings(l, p) };
    std::vector<int32_t> at;
    at.reserve(heights.size());
    for (auto const &[t, h] : heights) { at.push_back(h); }
    REQUIRE(at.size() == 2);
    CHECK((imax(at[0], at[1]) - imin(at[0], at[1])) >= seat_pitch(p));
    CHECK(cost_terms(l.c, l.g, l.z, l.r, {}, one_row(p)).crowding == 0);
  }
}

TEST_CASE("gauntlet: a label beside a route across a divider sits clear of the divider") {
  // `sliced` at row 0 and searched, with a box sized for the label's text.
  for (scav_profile const &p : { readable(), compact() }) {
    Chart const probe{ loaded("sliced.scav") };
    std::vector<scav_path_box> boxes;
    for (uint32_t t = 0; t < probe.transitions.size(); ++t) {
      int32_t const chars{ static_cast<int32_t>(probe.transitions[t].label.len) };
      if (chars == 0) { continue; }
      boxes.push_back({ .subject = t,
                        .w = ((chars * p.font_size_grid * 11) / 20) + p.pad,
                        .h = label_line_height(p),
                        .order = 0 });
    }
    REQUIRE(boxes.size() == 1);
    scav_spaces const s{ .path_box = boxes.data(),
                         .n_path_box = static_cast<uint32_t>(boxes.size()),
                         .path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box)) };
    for (bool const row_zero : { true, false }) {
      CAPTURE(p.profile_id);
      CAPTURE(row_zero);
      Laid l;
      lay("sliced.scav", row_zero ? one_row(p) : p, l, s, nullptr);
      REQUIRE(l.r.placed.size() == 1);
      std::vector<Divider> const lines{ dividers_of(l) };
      REQUIRE(lines.size() == 1);
      Divider const &d{ lines[0] };
      scav_rect const line{ d.vertical ? scav_rect{ .x = d.line,
                                                    .y = d.along_lo,
                                                    .w = 0,
                                                    .h = d.along_hi - d.along_lo }
                                       : scav_rect{ .x = d.along_lo,
                                                    .y = d.line,
                                                    .w = d.along_hi - d.along_lo,
                                                    .h = 0 } };
      CAPTURE(l.r.placed[0].x);
      CAPTURE(l.r.placed[0].y);
      CHECK_FALSE(overlaps(l.r.placed[0], line));
    }
  }
}

TEST_CASE(
    "gauntlet: a state's region divider runs down the middle of the gap, across both") {
  Laid l;
  lay("sliced.scav", one_row(readable()), l);
  uint32_t const running{ state_named(l.c, "Running") };
  REQUIRE(running != INVALID);
  Span const subs{ l.c.states[running].submachines };
  REQUIRE(subs.len == 2);
  scav_rect const a{ l.z.sub[l.c.submachine_ids[subs.off].v] };
  scav_rect const b{ l.z.sub[l.c.submachine_ids[subs.off + 1].v] };
  REQUIRE((a.y + a.h) <= b.y);  // stacked at row 0
  PodVector<scav_rect> lines;
  state_dividers(l.c, l.z, running, lines);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0].y == ((a.y + a.h) + ((b.y - (a.y + a.h)) / 2)));
  CHECK(lines[0].h == 0);
  CHECK(lines[0].x == imin(a.x, b.x));
  CHECK((lines[0].x + lines[0].w) == imax(a.x + a.w, b.x + b.w));
  lines.clear();
  state_dividers(l.c, l.z, state_named(l.c, "Above"), lines);
  CHECK(lines.empty());
}

TEST_CASE(
    "gauntlet: a label over an enclosing state's region divider is charged as a label") {
  // `sliced` at row 0 with its label box moved across `Running`'s divider.
  scav_profile const p{ readable() };
  Chart const probe{ loaded("sliced.scav") };
  std::vector<scav_path_box> boxes;
  for (uint32_t t = 0; t < probe.transitions.size(); ++t) {
    if (probe.transitions[t].label.len == 0) { continue; }
    boxes.push_back({ .subject = t, .w = 640, .h = label_line_height(p), .order = 0 });
  }
  REQUIRE(boxes.size() == 1);
  scav_spaces const s{ .path_box = boxes.data(),
                       .n_path_box = static_cast<uint32_t>(boxes.size()),
                       .path_box_stride = static_cast<uint32_t>(sizeof(scav_path_box)) };
  Laid l;
  lay("sliced.scav", one_row(p), l, s, nullptr);
  REQUIRE(l.r.placed.size() == 1);
  uint32_t const running{ state_named(l.c, "Running") };
  PodVector<scav_rect> lines;
  state_dividers(l.c, l.z, running, lines);
  REQUIRE(lines.size() == 1);
  CostTerms const clear{ cost_terms(l.c, l.g, l.z, l.r, s, one_row(p)) };
  scav_rect &box{ l.r.placed[0] };
  box.y = lines[0].y - (box.h / 2);
  // The first spot along the divider clear of every state but `Running`.
  bool found{ false };
  for (box.x = lines[0].x; !found && ((box.x + box.w) <= (lines[0].x + lines[0].w));
       box.x += 32) {
    found = true;
    for (uint32_t st = 0; st < l.c.states.size(); ++st) {
      found = found && ((st == running) || !overlaps(box, l.z.state[st]));
    }
  }
  box.x -= 32;
  REQUIRE(found);
  CostTerms const across{ cost_terms(l.c, l.g, l.z, l.r, s, one_row(p)) };
  CHECK(across.label == (clear.label + 1));
  CHECK(across.label_over_box == clear.label_over_box);
}

TEST_CASE("gauntlet: every crossing between two regions is square and on its slot" *
          doctest::test_suite("full")) {
  // Every chart at row 0 and shipped; no route runs along a gap between two regions.
  uint32_t crossings{ 0 };
  for (char const *name : GAUNTLET) {
    for (scav_profile const &p : { readable(), compact() }) {
      for (bool const row_zero : { true, false }) {
        CAPTURE(name);
        CAPTURE(p.profile_id);
        CAPTURE(row_zero);
        Laid l;
        lay(name, row_zero ? one_row(p) : p, l);
        crossings += static_cast<uint32_t>(check_crossings(l, p).size());
        CHECK(gap_runs(l) == 0);
      }
    }
  }
  CHECK(crossings >= 40U);
}

namespace {

// Pairs of route ends at one point on the border of a filled state both ends name.
uint32_t shared_box_ends(Laid const &l) {
  std::vector<std::pair<uint32_t, scav_point>> ends;
  ends.reserve(2 * l.c.transitions.size());
  for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
    scav_span const route{ l.r.route[t] };
    if (route.len < 2) { continue; }
    Transition const &tr{ l.c.transitions[t] };
    for (uint32_t end = 0; end < 2; ++end) {
      uint32_t const st{ (end == 0) ? tr.src.v : tr.dst.v };
      scav_point const at{
        l.r.points[(end == 0) ? route.off : (route.off + route.len - 1)]
      };
      if (kind_inscribed(l.c.states[st].kind) || !on_border(at, l.z.state[st])) {
        continue;
      }
      ends.emplace_back(st, at);
    }
  }
  uint32_t shared{ 0 };
  for (uint32_t i = 0; i < ends.size(); ++i) {
    for (uint32_t j = i + 1; j < ends.size(); ++j) {
      shared += ((ends[i].first == ends[j].first) && same(ends[i].second, ends[j].second))
                    ? 1U
                    : 0U;
    }
  }
  return shared;
}

// The least gap between `n` seats on face `face` of state `st`: a line of text, or the
// face's run between its insets split evenly where the run holds less.
Wide least_seat_gap(Laid const &l,
                    scav_profile const &p,
                    uint32_t st,
                    uint32_t face,
                    uint32_t n) {
  scav_rect const r{ l.z.state[st] };
  int32_t const arc{ state_corner_radius(l.c.states[st].kind, r, l.z.before[st].x - r.x) };
  int32_t const len{ (face < 2) ? r.h : r.w };
  int32_t const inset{ imin(imax(route_clearance(p), arc), len / 2) };
  Wide const room{ Wide{ len } - (Wide{ 2 } * inset) };
  Wide const line{ imax(route_clearance(p), label_line_height(p)) };
  return (n < 2) ? Wide{ 0 } : imin(line, room / (n - 1));
}

// Crossings between the segments of routes `t` and `u`.
uint32_t crossings_between(Laid const &l, uint32_t t, uint32_t u) {
  scav_span const a{ l.r.route[t] };
  scav_span const b{ l.r.route[u] };
  uint32_t n{ 0 };
  for (uint32_t i = 0; (i + 1) < a.len; ++i) {
    for (uint32_t j = 0; (j + 1) < b.len; ++j) {
      n += crosses(l.r.points[a.off + i],
                   l.r.points[a.off + i + 1],
                   l.r.points[b.off + j],
                   l.r.points[b.off + j + 1])
               ? 1U
               : 0U;
    }
  }
  return n;
}

}  // namespace

TEST_CASE("gauntlet: a wide fan-out's departures take their own seats, a line apart") {
  // On each face of Reset the departures sit a line apart, or as evenly as the face holds
  // them, and no leg out of a first bend crosses another departure's first leg.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("fanout.scav", one_row(p), l);
    CHECK(shared_box_ends(l) == 0);
    uint32_t const reset{ state_named(l.c, "Reset") };
    REQUIRE(reset != INVALID);
    scav_rect const box{ l.z.state[reset] };
    std::vector<uint32_t> out;
    for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
      if ((l.r.route[t].len >= 2) && (l.c.transitions[t].src.v == reset)) {
        out.push_back(t);
      }
    }
    REQUIRE(out.size() == 8);
    for (uint32_t face = 0; face < 4; ++face) {
      std::vector<int32_t> seats;
      for (uint32_t const t : out) {
        scav_point const at{ l.r.points[l.r.route[t].off] };
        if (face_of(at, box) == face) { seats.push_back((face < 2) ? at.y : at.x); }
      }
      std::ranges::sort(seats);
      Wide const least{
        least_seat_gap(l, p, reset, face, static_cast<uint32_t>(seats.size()))
      };
      for (uint32_t k = 1; k < seats.size(); ++k) {
        CAPTURE(face);
        CAPTURE(k);
        CHECK((Wide{ seats[k] } - seats[k - 1]) >= least);
      }
    }
    for (uint32_t const t : out) {
      scav_span const a{ l.r.route[t] };
      for (uint32_t const u : out) {
        scav_span const b{ l.r.route[u] };
        if ((u == t) || (a.len < 3) ||
            (face_of(l.r.points[a.off], box) != face_of(l.r.points[b.off], box))) {
          continue;
        }
        CAPTURE(t);
        CAPTURE(u);
        CHECK_FALSE(crosses(l.r.points[a.off + 1],
                            l.r.points[a.off + 2],
                            l.r.points[b.off],
                            l.r.points[b.off + 1]));
      }
    }
  }
}

TEST_CASE(
    "gauntlet: a round trip seated at the end of a face parts as one, both straight") {
  // Small's face holds the pair a line apart; both legs run straight to Tall.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("offset.scav", one_row(p), l);
    uint32_t const there{ between(l.c, "Tall", "Small") };
    uint32_t const back{ between(l.c, "Small", "Tall") };
    uint32_t const small{ state_named(l.c, "Small") };
    REQUIRE(there != INVALID);
    REQUIRE(back != INVALID);
    scav_span const a{ l.r.route[there] };
    scav_span const b{ l.r.route[back] };
    CHECK(a.len == 2);
    CHECK(b.len == 2);
    CHECK(crossings_between(l, there, back) == 0);
    REQUIRE(a.len >= 2);
    REQUIRE(b.len >= 2);
    scav_point const a1{ l.r.points[a.off + a.len - 1] };
    scav_point const b0{ l.r.points[b.off] };
    uint32_t const face{ face_of(a1, l.z.state[small]) };
    REQUIRE(face == face_of(b0, l.z.state[small]));
    Wide const apart{ (face < 2) ? (Wide{ b0.y } - a1.y) : (Wide{ b0.x } - a1.x) };
    CAPTURE(apart);
    CHECK(((apart < 0) ? -apart : apart) >= least_seat_gap(l, p, small, face, 2));
  }
}

TEST_CASE("gauntlet: a round trip to a state offset on both axes does not cross itself") {
  // Unpinned the pair bends between the facing faces; pinned out of Wide's bottom and
  // into Far's left it turns one corner each.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("diagonal.scav", one_row(p), l);
    uint32_t const there{ between(l.c, "Wide", "Far") };
    uint32_t const back{ between(l.c, "Far", "Wide") };
    REQUIRE(there != INVALID);
    REQUIRE(back != INVALID);
    CHECK(crossings_between(l, there, back) == 0);
  }
  Chart const probe{ loaded("diagonal.scav") };
  uint32_t const there{ between(probe, "Wide", "Far") };
  uint32_t const back{ between(probe, "Far", "Wide") };
  REQUIRE(there != INVALID);
  REQUIRE(back != INVALID);
  SearchPins seed;
  seed.ends.push_back({ .trans = TransId{ there }, .leg = 0, .end = 0, .face = 3 });
  seed.ends.push_back({ .trans = TransId{ there }, .leg = 0, .end = 1, .face = 0 });
  seed.ends.push_back({ .trans = TransId{ back }, .leg = 0, .end = 0, .face = 0 });
  seed.ends.push_back({ .trans = TransId{ back }, .leg = 0, .end = 1, .face = 3 });
  Laid l;
  lay("diagonal.scav", one_row(readable()), l, {}, &seed);
  scav_rect const wide{ l.z.state[state_named(l.c, "Wide")] };
  scav_rect const far{ l.z.state[state_named(l.c, "Far")] };
  scav_span const a{ l.r.route[there] };
  scav_span const b{ l.r.route[back] };
  REQUIRE(a.len >= 2);
  REQUIRE(b.len >= 2);
  CHECK(face_of(l.r.points[a.off], wide) == 3);
  CHECK(face_of(l.r.points[a.off + a.len - 1], far) == 0);
  CHECK(face_of(l.r.points[b.off], far) == 0);
  CHECK(face_of(l.r.points[b.off + b.len - 1], wide) == 3);
  CHECK(crossings_between(l, there, back) == 0);
}

namespace {

// The start arrow into `state`: the transition out of an initial that ends on it.
uint32_t start_into(Chart const &c, std::string_view state) {
  uint32_t const st{ state_named(c, state) };
  for (uint32_t t = 0; t < c.transitions.size(); ++t) {
    Transition const &tr{ c.transitions[t] };
    if ((tr.dst.v == st) && (c.states[tr.src.v].kind == StateKind::Initial)) { return t; }
  }
  return INVALID;
}

// Whether start arrow `t` ends strictly between two other route ends on the same face of
// its target's box.
bool sandwiched(Laid const &l, uint32_t t) {
  Transition const &tr{ l.c.transitions[t] };
  scav_rect const box{ l.z.state[tr.dst.v] };
  scav_span const route{ l.r.route[t] };
  if (route.len < 2) { return false; }
  scav_point const end{ l.r.points[route.off + route.len - 1] };
  uint32_t const face{ face_of(end, box) };
  if (face == INVALID) { return false; }
  auto const along = [&](scav_point at) { return (face >= 2) ? at.x : at.y; };
  bool before{ false };
  bool after{ false };
  for (uint32_t u = 0; u < l.c.transitions.size(); ++u) {
    scav_span const other{ l.r.route[u] };
    if ((u == t) || (other.len < 2)) { continue; }
    Transition const &o{ l.c.transitions[u] };
    for (uint32_t const k : { 0U, other.len - 1 }) {
      if (((k == 0) ? o.src.v : o.dst.v) != tr.dst.v) { continue; }
      scav_point const at{ l.r.points[other.off + k] };
      if (face_of(at, box) != face) { continue; }
      before = before || (along(at) < along(end));
      after = after || (along(at) > along(end));
    }
  }
  return before && after;
}

// Every event `name`'s layout at `p` from `seed` emits, on one thread.
std::vector<TraceEvent> traced(char const *name,
                               scav_profile const &p,
                               SearchPins const &seed,
                               Chart &c) {
  c = loaded(name);
  std::vector<scav_placed> placed;
  std::vector<Diagnostic> diags;
  TraceRecord t{ c };
  trace_sink_set(&t);
  bool const ran{ layout_run(c,
                             {},
                             { .profile = p, .router = 0, .threads = 1 },
                             placed,
                             diags,
                             nullptr,
                             nullptr,
                             INVALID,
                             nullptr,
                             nullptr,
                             &seed) };
  trace_sink_set(nullptr);
  REQUIRE(ran);
  return t.events();
}

// Where the trace says the start dot into `state` was seated, or INVALID.
uint32_t seated_at(std::vector<TraceEvent> const &events, Chart const &c, uint32_t t) {
  uint32_t at{ INVALID };
  for (TraceEvent const &e : events) {
    if ((e.kind == TraceKind::PseudostateSeated) &&
        (e.seated.state == c.transitions[t].src.v)) {
      at = e.seated.at;
    }
  }
  return at;
}

// `sandwich` with `Main -> Side` reversed and ranks running down: `Side`'s round trip and
// the start dot all arrive at `Main`'s top face.
SearchPins sandwich_seed() {
  Chart const probe{ loaded("sandwich.scav") };
  uint32_t const go{ between(probe, "Main", "Side") };
  REQUIRE(go != INVALID);
  return { .reverses = { { .trans = TransId{ go }, .leg = 0 } },
           .orients = { { .frame = SubmachineId{ 0 } } } };
}

// `across` with `* -> One` pinned to `One`'s leading cross face, ranks running down where
// `down` is set.
SearchPins across_seed(bool down) {
  Chart const probe{ loaded("across.scav") };
  uint32_t const start{ start_into(probe, "One") };
  REQUIRE(start != INVALID);
  SearchPins seed;
  seed.ends.push_back(
      { .trans = TransId{ start }, .leg = 0, .end = 1, .face = down ? 0U : 2U });
  if (down) { seed.orients.push_back({ .frame = SubmachineId{ 0 } }); }
  return seed;
}

}  // namespace

TEST_CASE("gauntlet: a start arrow beside a round trip lands outside it") {
  // `Side`'s round trip and the start arrow share `Main`'s top face; the start arrow's end
  // is not between the round trip's.
  SearchPins const seed{ sandwich_seed() };
  for (scav_profile const &p : { one_row(readable()), one_row(compact()) }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("sandwich.scav", p, l, {}, &seed);
    uint32_t const start{ start_into(l.c, "Main") };
    REQUIRE(start != INVALID);
    REQUIRE(l.o.sub_down[0] != 0);
    scav_span const route{ l.r.route[start] };
    REQUIRE(route.len >= 2);
    CHECK(face_of(l.r.points[route.off + route.len - 1],
                  l.z.state[state_named(l.c, "Main")]) == 2);
    CHECK_FALSE(sandwiched(l, start));
    Chart c;
    CHECK(seated_at(traced("sandwich.scav", p, seed, c), c, start) ==
          static_cast<uint32_t>(SeatAt::Aside));
  }
}

TEST_CASE("gauntlet: no start arrow lands between two other route ends on its target" *
          doctest::test_suite("full")) {
  for (char const *name : GAUNTLET) {
    for (scav_profile const &p :
         { readable(), compact(), one_row(readable()), one_row(compact()) }) {
      std::string const chart{ name };
      CAPTURE(chart);
      CAPTURE(p.profile_id);
      CAPTURE(p.portfolio_m);
      Laid l;
      lay(name, p, l);
      for (uint32_t t = 0; t < l.c.transitions.size(); ++t) {
        if (l.c.states[l.c.transitions[t].src.v].kind != StateKind::Initial) { continue; }
        CAPTURE(t);
        CHECK_FALSE(sandwiched(l, t));
      }
    }
  }
}

TEST_CASE("gauntlet: a start arrow pinned to its state's leading cross face sits across") {
  // The dot sits centred on `One` along the ranks, `node_sep` before it across them, and
  // enters that face by one straight leg.
  for (bool const down : { false, true }) {
    SearchPins const seed{ across_seed(down) };
    for (scav_profile const &p : { one_row(readable()), one_row(compact()) }) {
      CAPTURE(down);
      CAPTURE(p.profile_id);
      Laid l;
      lay("across.scav", p, l, {}, &seed);
      REQUIRE((l.o.sub_down[0] != 0) == down);
      uint32_t const start{ start_into(l.c, "One") };
      REQUIRE(start != INVALID);
      scav_rect const one{ l.z.state[state_named(l.c, "One")] };
      scav_rect const dot{ l.z.state[l.c.transitions[start].src.v] };
      if (down) {
        CHECK((dot.y + (dot.h / 2)) == (one.y + (one.h / 2)));
        CHECK((dot.x + dot.w + p.node_sep) == one.x);
      } else {
        CHECK((dot.x + (dot.w / 2)) == (one.x + (one.w / 2)));
        CHECK((dot.y + dot.h + p.node_sep) == one.y);
      }
      scav_span const route{ l.r.route[start] };
      REQUIRE(route.len == 2);
      CHECK(face_of(l.r.points[route.off + 1], one) == (down ? 0U : 2U));
      Chart c;
      CHECK(seated_at(traced("across.scav", p, seed, c), c, start) ==
            static_cast<uint32_t>(SeatAt::Across));
    }
  }
}

TEST_CASE("gauntlet: a start dot whose own rank lengthens its frame sits across") {
  // Before `One` in a rank of its own, the dot would make a fourth rank; the search seats
  // it across, so the start arrow runs across the ranks.
  for (scav_profile const &p : { readable(), compact() }) {
    CAPTURE(p.profile_id);
    Laid l;
    lay("across.scav", p, l);
    uint32_t const start{ start_into(l.c, "One") };
    REQUIRE(start != INVALID);
    scav_span const route{ l.r.route[start] };
    REQUIRE(route.len == 2);
    scav_point const from{ l.r.points[route.off] };
    scav_point const to{ l.r.points[route.off + 1] };
    CHECK((from.x == to.x) == (l.o.sub_down[0] == 0));
  }
}
