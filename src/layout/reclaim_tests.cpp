// The lane reclaim on hand-built charts: phases 1 to 3, then the reclaim alone.

#include "layout/reclaim.h"

#include "layout/decompose.h"
#include "layout/order.h"
#include "layout/route.h"
#include "layout/router.h"
#include "layout/size.h"
#include "layout/tests/trace_record.h"
#include "layout/trace.h"
#include "scav/scav_core.h"
#include "scav/scav_layout.h"
#include "scav/scav_layout_c.h"
#include "scav_pod_vector.h"

#include "doctest.h"

#include <cstdint>
#include <vector>

namespace scav {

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

}  // namespace scav

namespace {

using namespace scav;

// One chart through ordering, sizing with the facing pass, and unlabelled routing.
struct Phases {
  Chart c;
  SplitGraph g;
  SubmachineOrders o;
  SizedLayout z;
  Routes r;
};

// `Outside` and `Box { Held }`: Held's two routes cross Box's leading face, so Box's frame
// reserves lane room before Held that they leave empty. The root reserves room between
// Outside and Box, and the route back bends in it.
struct Held {
  SubmachineId root, inner;
  StateId outside, box, held;
  TransId in, out;
};

Held build_held(Chart &c) {
  Held h{};
  h.root = build_chart(c, "t", {});
  StateId const start{ build_state(c, h.root, {}, StateKind::Initial, {}) };
  h.outside = build_state(c, h.root, "Outside", StateKind::Normal, {});
  h.box = build_state(c, h.root, "Box", StateKind::Normal, {});
  h.inner = build_submachine(c, h.box, {}, {});
  h.held = build_state(c, h.inner, "Held", StateKind::Normal, {});
  build_trans(c, start, h.outside, TransKind::Default, {});
  h.in = build_trans(c, h.outside, h.held, TransKind::Default, {});
  h.out = build_trans(c, h.held, h.outside, TransKind::Default, {});
  return h;
}

void lay_phases(Phases &l, scav_spaces const &s, scav_profile const &p) {
  l.g = decompose(l.c);
  SearchPins turned;
  REQUIRE(layout_test_laid_ordering(l.c,
                                    l.g,
                                    s,
                                    p,
                                    Row{ .knobs = p },
                                    SearchPins{},
                                    l.o,
                                    l.z,
                                    turned));
  l.r = route_transitions(l.c,
                          l.g,
                          l.o,
                          l.z,
                          s,
                          p,
                          *router_at(0),
                          1,
                          nullptr,
                          nullptr,
                          nullptr,
                          false);
}

scav_profile readable() {
  scav_profile p{};
  REQUIRE(profile_named("readable", p));
  return p;
}

bool on_border(scav_point at, scav_rect const &r) {
  bool const in_x{ (at.x >= r.x) && (at.x <= (r.x + r.w)) };
  bool const in_y{ (at.y >= r.y) && (at.y <= (r.y + r.h)) };
  return (in_x && ((at.y == r.y) || (at.y == (r.y + r.h)))) ||
         (in_y && ((at.x == r.x) || (at.x == (r.x + r.w))));
}

bool inside(scav_rect const &in, scav_rect const &out) {
  return (in.x >= out.x) && (in.y >= out.y) && ((in.x + in.w) <= (out.x + out.w)) &&
         ((in.y + in.h) <= (out.y + out.h));
}

// Every segment of every route runs along x or y.
bool orthogonal(Routes const &r) {
  for (scav_span const &span : r.route) {
    for (uint32_t k = 1; k < span.len; ++k) {
      scav_point const a{ r.points[span.off + k - 1] };
      scav_point const b{ r.points[span.off + k] };
      if ((a.x != b.x) && (a.y != b.y)) { return false; }
    }
  }
  return true;
}

// The places along x of route segments running along y strictly between `lo` and `hi`.
std::vector<int32_t> lanes_between(Routes const &r, int32_t lo, int32_t hi) {
  std::vector<int32_t> at;
  for (scav_span const &span : r.route) {
    for (uint32_t k = 1; k < span.len; ++k) {
      scav_point const a{ r.points[span.off + k - 1] };
      scav_point const b{ r.points[span.off + k] };
      if ((a.x == b.x) && (a.y != b.y) && (a.x > lo) && (a.x < hi)) { at.push_back(a.x); }
    }
  }
  return at;
}

}  // namespace

TEST_CASE("reclaim: an empty lane room closes, and its owner and the chart shrink by it") {
  Phases l;
  Held const h{ build_held(l.c) };
  scav_profile const p{ readable() };
  lay_phases(l, {}, p);
  int32_t const room{ 2 * label_line_height(p) };
  scav_rect const box{ l.z.state[h.box.v] };
  scav_rect const chart{ l.z.chart };
  REQUIRE((l.z.state[h.held.v].x - l.z.sub[h.inner.v].x) == (box_clearance(p) + room));

  reclaim_lanes(l.c, l.o, {}, p, l.z, l.r);
  CHECK((l.z.state[h.held.v].x - l.z.sub[h.inner.v].x) == box_clearance(p));
  CHECK(l.z.state[h.box.v].w == (box.w - room));
  CHECK(l.z.natural[h.box.v].w == l.z.state[h.box.v].w);
  CHECK(l.z.chart.w <= (chart.w - room));
  CHECK(l.z.sub[h.root.v].w == l.z.chart.w);
  CHECK(inside(l.z.state[h.held.v], l.z.sub[h.inner.v]));
  CHECK(inside(l.z.sub[h.inner.v], l.z.state[h.box.v]));

  // The routes still run square and end where they did on Held, Outside and Box's border.
  CHECK(orthogonal(l.r));
  scav_span const in{ l.r.route[h.in.v] };
  scav_span const out{ l.r.route[h.out.v] };
  REQUIRE(in.len >= 2);
  REQUIRE(out.len >= 2);
  CHECK(on_border(l.r.points[in.off], l.z.state[h.outside.v]));
  CHECK(on_border(l.r.points[in.off + in.len - 1], l.z.state[h.held.v]));
  CHECK(on_border(l.r.points[out.off], l.z.state[h.held.v]));
  CHECK(on_border(l.r.points[out.off + out.len - 1], l.z.state[h.outside.v]));
  REQUIRE(!l.r.slots.empty());
  for (scav_port_slot const &slot : l.r.slots) {
    CHECK(on_border({ .x = slot.x, .y = slot.y }, l.z.state[h.box.v]));
  }
}

TEST_CASE(
    "reclaim: a room a route bends in closes around its lane, a clearance each side") {
  // The root's room between Outside and Box holds the route back's one lane.
  Phases l;
  Held const h{ build_held(l.c) };
  scav_profile const p{ readable() };
  lay_phases(l, {}, p);
  scav_rect const outside{ l.z.state[h.outside.v] };
  int32_t const lo{ outside.x + outside.w };
  int32_t const gap{ l.z.state[h.box.v].x - lo };
  REQUIRE(lanes_between(l.r, lo, l.z.state[h.box.v].x).size() == 1);

  reclaim_lanes(l.c, l.o, {}, p, l.z, l.r);
  int32_t const hi{ l.z.state[h.box.v].x };
  CHECK((hi - lo) < gap);
  std::vector<int32_t> const lanes{ lanes_between(l.r, lo, hi) };
  REQUIRE(lanes.size() == 1);
  CHECK((lanes[0] - lo) >= box_clearance(p));
  CHECK((hi - lanes[0]) >= box_clearance(p));
  CHECK(orthogonal(l.r));
}

TEST_CASE("reclaim: a room holding only an end leg keeps the leg's least length") {
  // `From -> To` straight across one boundary; the room spans the whole gap between them.
  scav_profile const p{ readable() };
  for (StateKind const from : { StateKind::Initial, StateKind::Normal }) {
    for (int32_t const arrow : { -1, 0, box_clearance(p) / 2, 3 * box_clearance(p) }) {
      CAPTURE(static_cast<uint32_t>(from));
      CAPTURE(arrow);
      Phases l;
      SubmachineId const root{ build_chart(l.c, "t", {}) };
      StateId const src{ build_state(l.c, root, {}, from, {}) };
      StateId const dst{ build_state(l.c, root, "To", StateKind::Normal, {}) };
      TransId const t{ build_trans(l.c, src, dst, TransKind::Default, {}) };
      scav_path_clear const clear{ .src = 0, .dst = imax(arrow, 0) };
      scav_spaces const s{ .path_clear = (arrow < 0) ? nullptr : &clear,
                           .n_path_clear = (arrow < 0) ? 0U : 1U };
      lay_phases(l, s, p);

      bool const y{ l.o.sub_down[root.v] != 0 };
      auto const along = [y](scav_point at) { return y ? at.y : at.x; };
      scav_rect const a{ l.z.state[src.v] };
      int32_t const lo{ y ? (a.y + a.h) : (a.x + a.w) };
      int32_t const hi{ along({ .x = l.z.state[dst.v].x, .y = l.z.state[dst.v].y }) };
      scav_span const route{ l.r.route[t.v] };
      REQUIRE(route.len == 2);
      REQUIRE(along(l.r.points[route.off]) == lo);
      REQUIRE(along(l.r.points[route.off + 1]) == hi);
      uint32_t const anchor{ l.o.state_node[dst.v] };
      int32_t const base{ along(l.z.node[anchor]) };
      l.z.lanes = { { .frame = root.v,
                      .boundary = l.o.nodes[l.o.state_node[src.v]].rank,
                      .anchor = anchor,
                      .lo = lo - base,
                      .hi = hi - base,
                      .room = hi - lo,
                      .down = y ? uint8_t{ 1 } : uint8_t{ 0 } } };
      int32_t const least{ imax(box_clearance(p), clear.dst) };
      REQUIRE((hi - lo) > least);

      reclaim_lanes(l.c, l.o, s, p, l.z, l.r);
      CHECK((along(l.r.points[route.off + 1]) - along(l.r.points[route.off])) == least);
    }
  }
}

TEST_CASE("reclaim: an owner its header holds wide keeps the room") {
  // Box's header asks for more width than its contents with the room: nothing moves.
  Phases l;
  Held const h{ build_held(l.c) };
  scav_profile const p{ readable() };
  PodVector<scav_box_space> boxes(l.c.states.size());
  boxes[h.box.v].min_w = 40000;
  scav_spaces const s{ .box_state = boxes.data(),
                       .n_box_state = static_cast<uint32_t>(boxes.size()) };
  lay_phases(l, s, p);
  int32_t const held{ l.z.state[h.held.v].x - l.z.sub[h.inner.v].x };
  scav_rect const box{ l.z.state[h.box.v] };
  REQUIRE(held > box_clearance(p));

  TraceRecord t;
  trace_sink_set(&t);
  reclaim_lanes(l.c, l.o, s, p, l.z, l.r);
  trace_sink_set(nullptr);
  CHECK(l.z.state[h.box.v].w == box.w);
  CHECK((l.z.state[h.held.v].x - l.z.sub[h.inner.v].x) == held);
  uint32_t floored{ 0 };
  for (TraceEvent const &e : t.events()) {
    if ((e.kind != TraceKind::LanesRouted) || (e.frame != h.inner.v)) { continue; }
    CHECK(e.lanes.closed == 0);
    floored += (static_cast<LaneLimit>(e.pass) == LaneLimit::Floor) ? 1U : 0U;
  }
  CHECK(floored == 1U);
}
