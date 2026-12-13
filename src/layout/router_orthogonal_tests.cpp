// Tests each orthogonal router function on its own, every input written inline.
// The search is checked against hand-computed answers, a Dijkstra and a second A*.

#include "layout/router_orthogonal.h"

#include "layout/router.h"
#include "layout/tests/trace_record.h"
#include "layout/trace.h"
#include "scav/scav_layout.h"
#include "scav_int.h"
#include "scav_pod_vector.h"
#include "scav_stable_sort.h"

#include "doctest.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

namespace scav {

// Test-only prototype of the SCAV_INTERNAL turn count in `cost.cpp`.
int32_t cost_path_turns(scav_rect const &s,
                        uint32_t s_face,
                        PodVector<scav_point> const &via,
                        scav_rect const &t,
                        uint32_t t_face);

// Test-only prototypes of the SCAV_INTERNAL slide limit and test switches in
// `router_orthogonal.cpp`.
Wide ortho_slide_limit(OrthoGrid const &g,
                       PodVector<uint32_t> const &starts,
                       scav_point seat,
                       scav_point ring,
                       uint32_t to,
                       scav_point const *tail,
                       uint32_t tail_len,
                       Wide before);
void ortho_test_slide_verify(bool on);
uint64_t ortho_test_slide_checked();
uint64_t ortho_test_slide_stopped();
uint64_t ortho_test_slide_mismatches();
OrthoSlideCheck ortho_test_slide_last();

}  // namespace scav

namespace {

using namespace scav;

constexpr bool operator==(scav_point const &a, scav_point const &b) {
  return (a.x == b.x) && (a.y == b.y);
}

constexpr scav_point pt(int32_t x, int32_t y) { return { .x = x, .y = y }; }

constexpr scav_rect rect(int32_t x, int32_t y, int32_t w, int32_t h) {
  return { .x = x, .y = y, .w = w, .h = h };
}

scav_profile profile() {
  scav_profile p{};
  REQUIRE(profile_named("readable", p));
  return p;
}

// Each end's aim where no net has a waypoint: the other end, `2 * nets.size()` points.
PodVector<scav_point> aims(PodVector<RouteNet> const &nets) {
  PodVector<scav_point> out;
  for (RouteNet const &net : nets) {
    out.push_back(net.dst);
    out.push_back(net.src);
  }
  return out;
}

// --- Helpers; the checkers are independent of the router ---

// The cost scorer's Tier-0 predicate, rewritten: a segment enters the rect's
// interior if either end is strictly inside or it properly crosses a side.
bool enters_box(scav_point a, scav_point b, scav_rect const &r) {
  auto const strictly_in = [&r](scav_point p) {
    return (p.x > r.x) && (p.x < (r.x + r.w)) && (p.y > r.y) && (p.y < (r.y + r.h));
  };
  if (strictly_in(a) || strictly_in(b)) { return true; }
  // A crossing: overlap on the segment's axis, strict straddle on the other.
  if (a.y == b.y) {
    int32_t const lo{ imin(a.x, b.x) };
    int32_t const hi{ imax(a.x, b.x) };
    return (a.y > r.y) && (a.y < (r.y + r.h)) && (lo < (r.x + r.w)) && (hi > r.x);
  }
  if (a.x == b.x) {
    int32_t const lo{ imin(a.y, b.y) };
    int32_t const hi{ imax(a.y, b.y) };
    return (a.x > r.x) && (a.x < (r.x + r.w)) && (lo < (r.y + r.h)) && (hi > r.y);
  }
  FAIL("a route segment was not axis-aligned");
  return true;
}

// Dijkstra cost by O(V^2) scan of the plane-split graph; -1 when `to` is unreachable.
// A plane below 2 fixes the plane the path leaves `from` or reaches `to` in.
Wide reference_cost(OrthoGrid const &g,
                    uint32_t from,
                    uint32_t to,
                    Wide bend,
                    uint32_t from_plane = INVALID,
                    uint32_t to_plane = INVALID) {
  size_t const nodes{ size_t{ g.nx() } * g.ny() * 2 };
  PodVector<Wide> dist(nodes, -1);
  PodVector<uint8_t> done(nodes, 0);
  for (uint32_t plane = 0; plane < 2; ++plane) {
    if ((from_plane >= 2) || (plane == from_plane)) {
      dist[(size_t{ from } * 2) + plane] = 0;
    }
  }
  for (;;) {
    uint32_t at{ INVALID };
    Wide best{ -1 };
    for (size_t i = 0; i < nodes; ++i) {
      if ((done[i] != 0) || (dist[i] < 0)) { continue; }
      if ((best < 0) || (dist[i] < best)) {
        best = dist[i];
        at = static_cast<uint32_t>(i);
      }
    }
    if (at == INVALID) { break; }
    done[at] = 1;
    uint32_t const v{ at / 2 };
    uint32_t const plane{ at % 2 };
    uint32_t const ix{ v % g.nx() };
    uint32_t const iy{ v / g.nx() };
    auto const edge = [&](uint32_t next, Wide w) {
      if ((dist[next] < 0) || (dist[next] > (best + w))) { dist[next] = best + w; }
    };
    edge((v * 2) + (1 - plane), bend);
    if (plane == 0) {
      if (((ix + 1) < g.nx()) && (g.pass_h[(iy * (g.nx() - 1)) + ix] != 0)) {
        edge(g.vertex(ix + 1, iy) * 2, Wide{ g.xs[ix + 1] } - g.xs[ix]);
      }
      if ((ix > 0) && (g.pass_h[(iy * (g.nx() - 1)) + (ix - 1)] != 0)) {
        edge(g.vertex(ix - 1, iy) * 2, Wide{ g.xs[ix] } - g.xs[ix - 1]);
      }
    } else {
      if (((iy + 1) < g.ny()) && (g.pass_v[(iy * g.nx()) + ix] != 0)) {
        edge((g.vertex(ix, iy + 1) * 2) + 1, Wide{ g.ys[iy + 1] } - g.ys[iy]);
      }
      if ((iy > 0) && (g.pass_v[((iy - 1) * g.nx()) + ix] != 0)) {
        edge((g.vertex(ix, iy - 1) * 2) + 1, Wide{ g.ys[iy] } - g.ys[iy - 1]);
      }
    }
  }
  Wide const a{ dist[size_t{ to } * 2] };
  Wide const b{ dist[(size_t{ to } * 2) + 1] };
  if (to_plane < 2) { return (to_plane == 0) ? a : b; }
  if (a < 0) { return b; }
  if (b < 0) { return a; }
  return imin(a, b);
}

// Length plus one bend per direction change, over a vertex path, and one more
// at each end whose fixed plane its first or last leg does not run in.
Wide path_cost(OrthoGrid const &g,
               PodVector<uint32_t> const &path,
               Wide bend,
               uint32_t from_plane = INVALID,
               uint32_t to_plane = INVALID) {
  Wide total{ 0 };
  uint32_t previous{ from_plane };
  for (uint32_t k = 0; (k + 1) < path.size(); ++k) {
    scav_point const a{ g.point(path[k]) };
    scav_point const b{ g.point(path[k + 1]) };
    Wide const dx{ (a.x < b.x) ? (Wide{ b.x } - a.x) : (Wide{ a.x } - b.x) };
    Wide const dy{ (a.y < b.y) ? (Wide{ b.y } - a.y) : (Wide{ a.y } - b.y) };
    total += dx + dy;
    uint32_t const axis{ (a.x == b.x) ? 1U : 0U };
    if ((previous < 2) && (axis != previous)) { total += bend; }
    previous = axis;
  }
  if ((to_plane < 2) && (previous < 2) && (previous != to_plane)) { total += bend; }
  return total;
}

// The bends `path_cost` counts on a vertex path, end turns included.
Wide bends_of(OrthoGrid const &g,
              PodVector<uint32_t> const &path,
              uint32_t from_plane,
              uint32_t to_plane) {
  return path_cost(g, path, 1, from_plane, to_plane) -
         path_cost(g, path, 0, from_plane, to_plane);
}

// The turns net `n`'s polyline makes: each change between horizontal and vertical.
int32_t route_bends(RouteOutput const &out, uint32_t n) {
  scav_span const at{ out.net_points[n] };
  int32_t bends{ 0 };
  for (uint32_t k = 1; (k + 1) < at.len; ++k) {
    scav_point const a{ out.points[at.off + k - 1] };
    scav_point const b{ out.points[at.off + k] };
    scav_point const c{ out.points[at.off + k + 1] };
    if ((a.x == b.x) != (b.x == c.x)) { ++bends; }
  }
  return bends;
}

// The seat table `route` builds.
PodVector<Seat> seats_of(PodVector<RouteNet> const &nets,
                         PodVector<uint8_t> const &inscribed = {},
                         PodVector<int32_t> const &corner = {}) {
  PodVector<Seat> out;
  ortho_seats(nets, inscribed, corner, out);
  return out;
}

// Every step is one grid edge, in bounds, and passable.
void check_path_is_walkable(OrthoGrid const &g, PodVector<uint32_t> const &path) {
  for (uint32_t k = 0; (k + 1) < path.size(); ++k) {
    uint32_t const ax{ path[k] % g.nx() };
    uint32_t const ay{ path[k] / g.nx() };
    uint32_t const bx{ path[k + 1] % g.nx() };
    uint32_t const by{ path[k + 1] / g.nx() };
    CAPTURE(ax);
    CAPTURE(ay);
    CAPTURE(bx);
    CAPTURE(by);
    if (ay == by) {
      bool const adjacent{ ((ax + 1) == bx) || ((bx + 1) == ax) };
      REQUIRE(adjacent);
      CHECK(g.pass_h[(ay * (g.nx() - 1)) + imin(ax, bx)] != 0);
    } else {
      REQUIRE(ax == bx);
      bool const adjacent{ ((ay + 1) == by) || ((by + 1) == ay) };
      REQUIRE(adjacent);
      CHECK(g.pass_v[(imin(ay, by) * g.nx()) + ax] != 0);
    }
  }
}

// Checks `got` against `want` point by point with this file's `operator==`.
void check_points(PodVector<scav_point> const &got, PodVector<scav_point> const &want) {
  REQUIRE(got.size() == want.size());
  for (uint32_t i = 0; i < got.size(); ++i) {
    CAPTURE(i);
    CHECK((got[i] == want[i]));
  }
}

// A stateless integer hash: a case number fixes its inputs.
uint32_t mix(uint32_t x) {
  x ^= x >> 16U;
  x *= 0x7feb352dU;
  x ^= x >> 15U;
  x *= 0x846ca68bU;
  x ^= x >> 16U;
  return x;
}

// 0 and 1 as the search's two planes, and 2 as a free end.
constexpr uint32_t plane_of(uint32_t k) { return (k < 2) ? k : INVALID; }

// A second A* in the same total `(f, g, node)` order, on parallel arrays and a binary
// heap. Its paths must equal `ortho_search`'s node for node.
struct ReferenceSearch {
  PodVector<Wide> best;
  PodVector<uint32_t> parent, stamp;
  PodVector<Wide> heap_f, heap_g;
  PodVector<uint32_t> heap_node;
  uint32_t generation{ 0 };
  uint32_t expansions{ 0 };
  // Pops tied with the next entry on `f`, and on both `f` and `g`.
  uint32_t tied_f{ 0 };
  uint32_t tied_fg{ 0 };

  [[nodiscard]] bool before(uint32_t a, uint32_t b) const {
    if (heap_f[a] != heap_f[b]) { return heap_f[a] < heap_f[b]; }
    if (heap_g[a] != heap_g[b]) { return heap_g[a] < heap_g[b]; }
    return heap_node[a] < heap_node[b];
  }

  void swap_entries(uint32_t a, uint32_t b) {
    std::swap(heap_f[a], heap_f[b]);
    std::swap(heap_g[a], heap_g[b]);
    std::swap(heap_node[a], heap_node[b]);
  }

  void push(Wide f, Wide g, uint32_t node) {
    heap_f.push_back(f);
    heap_g.push_back(g);
    heap_node.push_back(node);
    uint32_t i{ static_cast<uint32_t>(heap_node.size()) - 1 };
    while ((i > 0) && before(i, (i - 1) / 2)) {
      swap_entries(i, (i - 1) / 2);
      i = (i - 1) / 2;
    }
  }

  void pop(Wide &f, Wide &g, uint32_t &node) {
    f = heap_f[0];
    g = heap_g[0];
    node = heap_node[0];
    heap_f[0] = heap_f.back();
    heap_g[0] = heap_g.back();
    heap_node[0] = heap_node.back();
    heap_f.pop_back();
    heap_g.pop_back();
    heap_node.pop_back();
    auto const n{ static_cast<uint32_t>(heap_node.size()) };
    uint32_t i{ 0 };
    for (;;) {
      uint32_t const left{ (2 * i) + 1 };
      uint32_t least{ i };
      if ((left < n) && before(left, least)) { least = left; }
      if (((left + 1) < n) && before(left + 1, least)) { least = left + 1; }
      if (least == i) { break; }
      swap_entries(i, least);
      i = least;
    }
    if ((n > 0) && (heap_f[0] == f)) {
      ++tied_f;
      if (heap_g[0] == g) { ++tied_fg; }
    }
  }

  bool search(OrthoGrid const &g,
              uint32_t from,
              uint32_t to,
              Wide bend,
              uint32_t budget,
              PodVector<uint32_t> &out,
              uint32_t from_plane = INVALID,
              uint32_t to_plane = INVALID) {
    out.clear();
    uint32_t const vertices{ g.nx() * g.ny() };
    if ((vertices == 0) || (from >= vertices) || (to >= vertices)) { return false; }
    if (g.pass_h.empty() && (g.nx() > 1)) { return false; }
    uint32_t const nodes{ vertices * 2 };
    if (stamp.size() != nodes) {
      stamp.assign(nodes, 0);
      best.assign(nodes, 0);
      parent.assign(nodes, INVALID);
      generation = 0;
    }
    uint32_t const gen{ ++generation };
    scav_point const goal{ g.point(to) };
    // Quarter units, an end's turn one quarter under a bend.
    Wide const turn_w{ 4 * bend };
    Wide const end_w{ (bend > 0) ? (turn_w - 1) : turn_w };
    auto const heuristic = [&](uint32_t node) {
      scav_point const at{ g.point(node / 2) };
      Wide const dx{ (at.x < goal.x) ? (Wide{ goal.x } - at.x) : (Wide{ at.x } - goal.x) };
      Wide const dy{ (at.y < goal.y) ? (Wide{ goal.y } - at.y) : (Wide{ at.y } - goal.y) };
      // Goal on this plane's line: add `end_w` if a fixed goal plane differs.
      // Else add `turn_w`, plus `end_w` if a fixed goal plane is not the other one.
      uint32_t const plane{ node % 2 };
      Wide const run{ 4 * (dx + dy) };
      if (((plane == 0) ? dy : dx) == 0) {
        return run + (((to_plane >= 2) || (plane == to_plane)) ? 0 : end_w);
      }
      return run + turn_w + (((to_plane >= 2) || ((1 - plane) == to_plane)) ? 0 : end_w);
    };
    heap_f.clear();
    heap_g.clear();
    heap_node.clear();
    for (uint32_t plane = 0; plane < 2; ++plane) {
      if ((from_plane < 2) && (plane != from_plane)) { continue; }
      uint32_t const node{ (from * 2) + plane };
      stamp[node] = gen;
      best[node] = 0;
      parent[node] = INVALID;
      push(heuristic(node), 0, node);
    }
    expansions = 0;
    uint32_t reached{ INVALID };
    while (!heap_node.empty()) {
      Wide top_f{ 0 };
      Wide top_g{ 0 };
      uint32_t node{ 0 };
      pop(top_f, top_g, node);
      if ((stamp[node] != gen) || (top_g != best[node])) { continue; }
      if (((node / 2) == to) && ((to_plane >= 2) || ((node % 2) == to_plane))) {
        reached = node;
        break;
      }
      if (++expansions > budget) { return false; }
      uint32_t const v{ node / 2 };
      uint32_t const plane{ node % 2 };
      uint32_t const ix{ v % g.nx() };
      uint32_t const iy{ v / g.nx() };
      auto const relax = [&](uint32_t next, Wide step) {
        Wide const g_next{ top_g + step };
        if ((stamp[next] == gen) && (best[next] <= g_next)) { return; }
        stamp[next] = gen;
        best[next] = g_next;
        parent[next] = node;
        push(g_next + heuristic(next), g_next, next);
      };
      bool const at_end{ ((v == from) && (plane == from_plane)) ||
                         ((v == to) && (to_plane < 2)) };
      relax((v * 2) + (1 - plane), at_end ? end_w : turn_w);
      if (plane == 0) {
        if (((ix + 1) < g.nx()) && (g.pass_h[(iy * (g.nx() - 1)) + ix] != 0)) {
          relax(g.vertex(ix + 1, iy) * 2, 4 * (Wide{ g.xs[ix + 1] } - g.xs[ix]));
        }
        if ((ix > 0) && (g.pass_h[(iy * (g.nx() - 1)) + (ix - 1)] != 0)) {
          relax(g.vertex(ix - 1, iy) * 2, 4 * (Wide{ g.xs[ix] } - g.xs[ix - 1]));
        }
      } else {
        if (((iy + 1) < g.ny()) && (g.pass_v[(iy * g.nx()) + ix] != 0)) {
          relax((g.vertex(ix, iy + 1) * 2) + 1, 4 * (Wide{ g.ys[iy + 1] } - g.ys[iy]));
        }
        if ((iy > 0) && (g.pass_v[((iy - 1) * g.nx()) + ix] != 0)) {
          relax((g.vertex(ix, iy - 1) * 2) + 1, 4 * (Wide{ g.ys[iy] } - g.ys[iy - 1]));
        }
      }
    }
    if (reached == INVALID) { return false; }
    PodVector<uint32_t> back;
    for (uint32_t node = reached; node != INVALID; node = parent[node]) {
      back.push_back(node / 2);
    }
    for (auto i = static_cast<uint32_t>(back.size()); i-- > 0;) {
      if (out.empty() || (out.back() != back[i])) { out.push_back(back[i]); }
    }
    return true;
  }
};

// A hand-built grid: `nx` by `ny` lines `pitch` apart, or at random gaps where
// `pitch` is 0, and each edge open with probability `open` in 256.
OrthoGrid lattice(uint32_t seed, uint32_t nx, uint32_t ny, int32_t pitch, uint32_t open) {
  OrthoGrid g;
  int32_t at{ 0 };
  for (uint32_t i = 0; i < nx; ++i) {
    g.xs.push_back(at);
    at += (pitch > 0) ? pitch : static_cast<int32_t>(1 + (mix((seed * 977U) + i) % 9U));
  }
  at = 0;
  for (uint32_t i = 0; i < ny; ++i) {
    g.ys.push_back(at);
    at += (pitch > 0) ? pitch : static_cast<int32_t>(1 + (mix((seed * 983U) + i) % 9U));
  }
  uint32_t k{ 0 };
  auto const coin = [&]() {
    return static_cast<uint8_t>((mix((seed * 7919U) + (k++)) % 256U) < open);
  };
  for (uint32_t i = 0; i < (ny * (nx - 1)); ++i) { g.pass_h.push_back(coin()); }
  for (uint32_t i = 0; i < ((ny - 1) * nx); ++i) { g.pass_v.push_back(coin()); }
  return g;
}

}  // namespace

// --- The blocking predicates ---

TEST_CASE("ortho: a horizontal segment blocks only on a strict interior cut") {
  scav_rect const r{ rect(10, 10, 20, 20) };  // x in [10,30], y in [10,30]

  // A segment on either border, or outside, does not block.
  CHECK(!ortho_blocks_h(r, 10, 0, 40));
  CHECK(!ortho_blocks_h(r, 30, 0, 40));
  CHECK(!ortho_blocks_h(r, 9, 0, 40));
  CHECK(!ortho_blocks_h(r, 31, 0, 40));

  // Clear of the box on the layering axis, at an interior height.
  CHECK(!ortho_blocks_h(r, 20, 0, 5));
  CHECK(!ortho_blocks_h(r, 20, 0, 10));   // ends on the left border
  CHECK(!ortho_blocks_h(r, 20, 30, 40));  // starts on the right border
  CHECK(!ortho_blocks_h(r, 20, 35, 40));

  // Any strict overlap of the interior.
  CHECK(ortho_blocks_h(r, 20, 0, 11));
  CHECK(ortho_blocks_h(r, 20, 29, 40));
  CHECK(ortho_blocks_h(r, 20, 12, 18));
  CHECK(ortho_blocks_h(r, 20, 0, 40));
  CHECK(ortho_blocks_h(r, 11, 0, 40));
  CHECK(ortho_blocks_h(r, 29, 0, 40));

  // A degenerate box has no interior to enter.
  CHECK(!ortho_blocks_h(rect(10, 10, 20, 0), 10, 0, 40));
  CHECK(!ortho_blocks_h(rect(10, 10, 0, 20), 20, 0, 40));
}

TEST_CASE("ortho: a vertical segment blocks on the same rule, axes swapped") {
  scav_rect const r{ rect(10, 10, 20, 20) };

  CHECK(!ortho_blocks_v(r, 10, 0, 40));
  CHECK(!ortho_blocks_v(r, 30, 0, 40));
  CHECK(!ortho_blocks_v(r, 9, 0, 40));
  CHECK(!ortho_blocks_v(r, 31, 0, 40));

  CHECK(!ortho_blocks_v(r, 20, 0, 5));
  CHECK(!ortho_blocks_v(r, 20, 0, 10));
  CHECK(!ortho_blocks_v(r, 20, 30, 40));

  CHECK(ortho_blocks_v(r, 20, 0, 11));
  CHECK(ortho_blocks_v(r, 20, 29, 40));
  CHECK(ortho_blocks_v(r, 20, 12, 18));
  CHECK(ortho_blocks_v(r, 11, 0, 40));
  CHECK(ortho_blocks_v(r, 29, 0, 40));

  CHECK(!ortho_blocks_v(rect(10, 10, 0, 20), 10, 0, 40));
  CHECK(!ortho_blocks_v(rect(10, 10, 20, 0), 20, 0, 40));
}

TEST_CASE("ortho: the two predicates agree with the cost scorer's own") {
  scav_rect const r{ rect(100, 100, 200, 200) };
  for (int32_t y = 60; y <= 340; y += 20) {
    for (int32_t x0 = 0; x0 <= 400; x0 += 50) {
      for (int32_t x1 = x0; x1 <= 400; x1 += 50) {
        CAPTURE(y);
        CAPTURE(x0);
        CAPTURE(x1);
        CHECK(ortho_blocks_h(r, y, x0, x1) == enters_box(pt(x0, y), pt(x1, y), r));
        CHECK(ortho_blocks_v(r, y, x0, x1) == enters_box(pt(y, x0), pt(y, x1), r));
      }
    }
  }
}

// --- Line condensing and lookup ---

TEST_CASE("ortho: condensing sorts, deduplicates, and keeps negatives") {
  PodVector<int32_t> empty;
  ortho_sort_unique(empty);
  CHECK(empty.empty());

  PodVector<int32_t> one{ 7 };
  ortho_sort_unique(one);
  CHECK(one == PodVector<int32_t>{ 7 });

  PodVector<int32_t> same{ 3, 3, 3, 3 };
  ortho_sort_unique(same);
  CHECK(same == PodVector<int32_t>{ 3 });

  PodVector<int32_t> sorted{ 1, 2, 3 };
  ortho_sort_unique(sorted);
  CHECK(sorted == PodVector<int32_t>{ 1, 2, 3 });

  PodVector<int32_t> mixed{ 5, -3, 5, 0, -3, 12, 0 };
  ortho_sort_unique(mixed);
  CHECK(mixed == PodVector<int32_t>{ -3, 0, 5, 12 });

  PodVector<int32_t> reversed{ 9, 8, 7, 6, 5 };
  ortho_sort_unique(reversed);
  CHECK(reversed == PodVector<int32_t>{ 5, 6, 7, 8, 9 });
}

TEST_CASE("ortho: condensing a long list is the stable sort's order, deduplicated") {
  // Lengths either side of the radix sort's cutoff: values spanning the sign bit and
  // every byte, runs of repeats, and lists whose low bytes all agree.
  uint64_t s{ 17 };
  auto const next = [&s]() {
    s = (s * 6364136223846793005ULL) + 1442695040888963407ULL;
    return static_cast<uint32_t>(s >> 32U);
  };
  for (uint32_t trial = 0; trial < 200; ++trial) {
    CAPTURE(trial);
    uint32_t const n{ 33 + (next() % 600) };
    uint32_t const shift{ (trial % 4) * 8 };
    PodVector<int32_t> got;
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t const raw{ (trial % 3 == 0) ? (next() % 50U) : next() };
      got.push_back(static_cast<int32_t>(raw << shift));
    }
    PodVector<int32_t> want{ got };
    scav_stable_sort(want, [](int32_t a, int32_t b) { return a < b; });
    uint32_t kept{ 0 };
    for (uint32_t i = 0; i < want.size(); ++i) {
      if ((kept == 0) || (want[i] != want[kept - 1])) { want[kept++] = want[i]; }
    }
    want.resize(kept);
    ortho_sort_unique(got);
    CHECK(got == want);
  }
}

TEST_CASE("ortho: the line lookup finds every value it was given") {
  PodVector<int32_t> const lines{ -40, -5, 0, 3, 17, 200 };
  for (uint32_t i = 0; i < lines.size(); ++i) {
    CAPTURE(i);
    CHECK(ortho_index_of(lines, lines[i]) == i);
  }
  // A value between two lines maps to the lower; values outside clamp to the ends.
  CHECK(ortho_index_of(lines, 4) == 3);
  CHECK(ortho_index_of(lines, -1000) == 0);
  CHECK(ortho_index_of(lines, 1000) == 5);

  PodVector<int32_t> const single{ 42 };
  CHECK(ortho_index_of(single, 42) == 0);
  CHECK(ortho_index_of(single, 0) == 0);
}

// --- The escape off a box ---

TEST_CASE("ortho: escaping leaves a point that is not strictly inside alone") {
  PodVector<scav_rect> const boxes{ rect(10, 10, 20, 20) };
  CHECK((ortho_escape(pt(0, 0), pt(100, 0), boxes) == pt(0, 0)));
  CHECK((ortho_escape(pt(50, 50), pt(0, 0), boxes) == pt(50, 50)));
  // A point on a border counts as outside.
  CHECK((ortho_escape(pt(10, 20), pt(100, 20), boxes) == pt(10, 20)));
  CHECK((ortho_escape(pt(30, 20), pt(100, 20), boxes) == pt(30, 20)));
  CHECK((ortho_escape(pt(20, 10), pt(20, 0), boxes) == pt(20, 10)));
  CHECK((ortho_escape(pt(20, 30), pt(20, 99), boxes) == pt(20, 30)));

  CHECK((ortho_escape(pt(20, 20), pt(0, 0), {}) == pt(20, 20)));
}

TEST_CASE("ortho: escaping moves to the border nearest where the route is going") {
  PodVector<scav_rect> const boxes{ rect(10, 10, 20, 20) };
  scav_point const centre{ pt(20, 20) };

  CHECK((ortho_escape(centre, pt(100, 20), boxes) == pt(30, 20)));   // right
  CHECK((ortho_escape(centre, pt(-100, 20), boxes) == pt(10, 20)));  // left
  CHECK((ortho_escape(centre, pt(20, -100), boxes) == pt(20, 10)));  // up
  CHECK((ortho_escape(centre, pt(20, 100), boxes) == pt(20, 30)));   // down

  // The escape moves along one axis.
  scav_point const away{ ortho_escape(centre, pt(500, 12), boxes) };
  CHECK(((away.x == centre.x) || (away.y == centre.y)));
}

TEST_CASE("ortho: an elongated box is left through a long face, not an end") {
  // The exit axis is the one the target lies farther outside the box on.
  PodVector<scav_rect> const bar{ rect(0, 0, 4, 60) };  // 4x60, ends at top and bottom
  scav_point const centre{ pt(2, 30) };

  // Targets far to either side, level with the bar near an end, exit by a long face.
  CHECK((ortho_escape(centre, pt(500, 1), bar) == pt(4, 30)));
  CHECK((ortho_escape(centre, pt(-500, 1), bar) == pt(0, 30)));
  CHECK((ortho_escape(centre, pt(500, 59), bar) == pt(4, 30)));

  // A target directly above or below leaves through an end.
  CHECK((ortho_escape(centre, pt(2, -500), bar) == pt(2, 0)));
  CHECK((ortho_escape(centre, pt(2, 500), bar) == pt(2, 60)));

  // The same on the transposed 60x4 bar.
  PodVector<scav_rect> const flat{ rect(0, 0, 60, 4) };
  CHECK((ortho_escape(pt(30, 2), pt(1, 500), flat) == pt(30, 4)));
  CHECK((ortho_escape(pt(30, 2), pt(1, -500), flat) == pt(30, 0)));
  CHECK((ortho_escape(pt(30, 2), pt(-500, 2), flat) == pt(0, 2)));
}

TEST_CASE("ortho: an end attaches where on the face its target is, not the middle") {
  // The face is chosen by separation; the point on it is the target's projection.
  scav_rect const bar{ rect(0, 0, 4, 60) };  // as above, a tall thin fork bar

  CHECK((ortho_attach_box(pt(500, 10), bar, 0, false, 0) == pt(4, 10)));
  CHECK((ortho_attach_box(pt(500, 50), bar, 0, false, 0) == pt(4, 50)));
  CHECK((ortho_attach_box(pt(-500, 20), bar, 0, false, 0) == pt(0, 20)));

  // A target past either end of the face clamps to that end.
  CHECK((ortho_attach_box(pt(5000, -500), bar, 0, false, 0) == pt(4, 0)));
  CHECK((ortho_attach_box(pt(5000, 900), bar, 0, false, 0) == pt(4, 60)));

  // A target above the bar leaves by the top end, at its x clamped to the face.
  CHECK((ortho_attach_box(pt(3, -500), bar, 0, false, 0) == pt(3, 0)));
  CHECK((ortho_attach_box(pt(-500, -5000), bar, 0, false, 0) == pt(0, 0)));
}

TEST_CASE("ortho: an attachment is held off the corners of its own face") {
  // Inset `clear` from each corner, or the midpoint on a face under two insets long.
  scav_rect const bar{ rect(0, 0, 4, 60) };
  CHECK((ortho_attach_box(pt(5000, -500), bar, 8, false, 0) == pt(4, 8)));
  CHECK((ortho_attach_box(pt(5000, 900), bar, 8, false, 0) == pt(4, 52)));
  CHECK((ortho_attach_box(pt(5000, 30), bar, 8, false, 0) == pt(4, 30)));

  // The 4-unit caps are shorter than two 8 insets: every cap exit lands at x = 2.
  CHECK((ortho_attach_box(pt(1, -5000), bar, 8, false, 0) == pt(2, 0)));
  CHECK((ortho_attach_box(pt(3, -5000), bar, 8, false, 0) == pt(2, 0)));
  CHECK((ortho_attach_box(pt(3, 5000), bar, 8, false, 0) == pt(2, 60)));
}

TEST_CASE("ortho: two ends wanting one seat are pushed apart along the face") {
  // A net each way between two boxes, starting on the same point of each face.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 100), rect(400, 0, 100, 100) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 50), .dst = pt(450, 50), .src_obstacle = 0, .dst_obstacle = 1 },
    { .src = pt(450, 50), .dst = pt(50, 50), .src_obstacle = 1, .dst_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(100, 50), pt(400, 50), pt(400, 50), pt(100, 50) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 0, at);

  // Seats are ordered by the net's direction through the face: net 0 runs + and takes
  // the lower seat at both boxes, staying straight; net 1 takes the higher.
  CHECK((at[0] == pt(100, 46)));  // net 0 leaves box 0
  CHECK((at[1] == pt(400, 46)));  // net 0 arrives at box 1
  CHECK((at[2] == pt(400, 54)));  // net 1 leaves box 1
  CHECK((at[3] == pt(100, 54)));  // net 1 arrives at box 0
}

TEST_CASE("ortho: a pair on one point and a seat beside it part as one run") {
  // A mixed pair on the right face at 150 and a departure at 154: one block, a step
  // apart about the three seats' mean, the pair's departure low.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 300) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 150), .dst = pt(900, 10), .src_obstacle = 0 },
    { .src = pt(900, 20), .dst = pt(50, 150), .dst_obstacle = 0 },
    { .src = pt(50, 150), .dst = pt(900, 30), .src_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(100, 150), pt(900, 10),  pt(900, 20),
                            pt(100, 150), pt(100, 154), pt(900, 30) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 0, at);
  CHECK((at[0] == pt(100, 143)));
  CHECK((at[3] == pt(100, 151)));
  CHECK((at[4] == pt(100, 159)));
}

TEST_CASE("ortho: an inscribed glyph's mixed midpoint is moved onto another face") {
  // Of the mixed pair, the end aimed farther outside the face's span moves.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 100) };
  PodVector<uint8_t> const inscribed{ 1 };
  PodVector<RouteNet> const nets{
    { .src = pt(900, 50), .dst = pt(50, 50), .dst_obstacle = 0 },
    { .src = pt(50, 50), .dst = pt(900, 900), .src_obstacle = 0 },
  };
  PodVector<scav_point> toward{ pt(50, 50), pt(900, 50), pt(900, 900), pt(50, 50) };
  PodVector<scav_point> at{ pt(900, 50), pt(100, 50), pt(100, 50), pt(900, 900) };
  ortho_reface_attachments(boxes, seats_of(nets, inscribed), toward, at);
  CHECK((at[1] == pt(100, 50)));  // the arrival keeps the face it was aimed along
  CHECK((at[2] == pt(50, 100)));  // and the departure takes the midpoint below it

  // Seats already on different faces, or on a non-inscribed box, stay where they are.
  PodVector<scav_point> apart{ pt(900, 50), pt(100, 50), pt(0, 50), pt(900, 900) };
  ortho_reface_attachments(boxes, seats_of(nets, inscribed), toward, apart);
  CHECK((apart[1] == pt(100, 50)));
  CHECK((apart[2] == pt(0, 50)));
  PodVector<scav_point> filled{ pt(900, 50), pt(100, 50), pt(100, 50), pt(900, 900) };
  ortho_reface_attachments(boxes, seats_of(nets), toward, filled);
  CHECK((filled[2] == pt(100, 50)));
}

TEST_CASE("ortho: a mark with no free face keeps both ends on the one it has") {
  // An arrival on each face; the departure on the right midpoint stays stacked there.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 100) };
  PodVector<uint8_t> const inscribed{ 1 };
  PodVector<RouteNet> const nets{
    { .src = pt(900, 50), .dst = pt(50, 50), .dst_obstacle = 0 },
    { .src = pt(-900, 50), .dst = pt(50, 50), .dst_obstacle = 0 },
    { .src = pt(50, -900), .dst = pt(50, 50), .dst_obstacle = 0 },
    { .src = pt(50, 900), .dst = pt(50, 50), .dst_obstacle = 0 },
    { .src = pt(50, 50), .dst = pt(900, 900), .src_obstacle = 0 },
  };
  PodVector<scav_point> toward{ pt(50, 50),   pt(900, 50),  pt(50, 50), pt(-900, 50),
                                pt(50, 50),   pt(50, -900), pt(50, 50), pt(50, 900),
                                pt(900, 900), pt(50, 50) };
  PodVector<scav_point> at{ pt(900, 50),  pt(100, 50), pt(-900, 50), pt(0, 50),
                            pt(50, -900), pt(50, 0),   pt(50, 900),  pt(50, 100),
                            pt(100, 50),  pt(900, 900) };
  ortho_reface_attachments(boxes, seats_of(nets, inscribed), toward, at);
  CHECK((at[1] == pt(100, 50)));
  CHECK((at[8] == pt(100, 50)));
}

TEST_CASE("ortho: two parallel faces with room in common seat one coordinate") {
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 300), rect(400, 100, 100, 300) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 150), .dst = pt(450, 250), .src_obstacle = 0, .dst_obstacle = 1 },
  };
  PodVector<scav_point> at{ pt(100, 250), pt(400, 150) };
  ortho_align_attachments(nets, boxes, seats_of(nets), 8, 16, 0, at);
  CHECK((at[0] == pt(100, 200)));  // halfway between the two centres, 150 and 250
  CHECK((at[1] == pt(400, 200)));

  // The reverse net aligns on the same coordinate.
  PodVector<RouteNet> const back{
    { .src = pt(450, 250), .dst = pt(50, 150), .src_obstacle = 1, .dst_obstacle = 0 },
  };
  PodVector<scav_point> other{ pt(400, 150), pt(100, 250) };
  ortho_align_attachments(back, boxes, seats_of(back), 8, 16, 0, other);
  CHECK((other[0] == pt(400, 200)));
  CHECK((other[1] == pt(100, 200)));

  // Clamped into what the shorter face can seat when the midpoint is off it.
  PodVector<scav_rect> const stubby{ rect(0, 0, 100, 300), rect(400, 200, 100, 40) };
  PodVector<RouteNet> const short_face{
    { .src = pt(50, 150), .dst = pt(450, 220), .src_obstacle = 0, .dst_obstacle = 1 },
  };
  PodVector<scav_point> reach{ pt(100, 220), pt(400, 208) };
  ortho_align_attachments(short_face, stubby, seats_of(short_face), 8, 16, 0, reach);
  // Halfway is 185; with no corner array a face seats to one unit of each end.
  CHECK((reach[0] == pt(100, 201)));
  CHECK((reach[1] == pt(400, 201)));
}

TEST_CASE("ortho: faces the clearance would keep apart still align on their arcs") {
  // Faces overlapping by 163, one more than twice the 81 arc.
  PodVector<scav_rect> const near{ rect(0, 0, 400, 653), rect(1000, 490, 400, 653) };
  PodVector<int32_t> const arcs{ 81, 81 };
  PodVector<RouteNet> const across{
    { .src = pt(400, 326), .dst = pt(1000, 816), .src_obstacle = 0, .dst_obstacle = 1 },
  };
  PodVector<scav_point> at{ pt(400, 557), pt(1000, 586) };
  ortho_align_attachments(across, near, seats_of(across, {}, arcs), 8, 16, 0, at);
  CHECK(at[0].y == at[1].y);
  // Inside both arcs: 81 off each face's ends is 81..572 and 571..1062.
  CHECK(at[0].y == 571);

  // Arc-inset runs that miss, 81..572 and 681..1172, leave both seats unchanged.
  PodVector<scav_rect> const far_apart{ rect(0, 0, 400, 653), rect(1000, 600, 400, 653) };
  PodVector<RouteNet> const missed{
    { .src = pt(400, 326), .dst = pt(1000, 926), .src_obstacle = 0, .dst_obstacle = 1 },
  };
  PodVector<scav_point> ends{ pt(400, 572), pt(1000, 681) };
  ortho_align_attachments(missed, far_apart, seats_of(missed, {}, arcs), 8, 16, 0, ends);
  CHECK(ends[0].y == 572);  // its own face's last seat, and no nearer
  CHECK(ends[1].y == 681);
}

TEST_CASE("ortho: faces with no run in common, or a corridor, are left alone") {
  // Perpendicular faces, disjoint faces, and a net with a waypoint keep their seats.
  PodVector<scav_rect> const apart{ rect(0, 0, 100, 100), rect(400, 900, 100, 100) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 50), .dst = pt(450, 950), .src_obstacle = 0, .dst_obstacle = 1 },
  };
  PodVector<scav_point> perpendicular{ pt(50, 100), pt(400, 950) };
  ortho_align_attachments(nets, apart, seats_of(nets), 8, 16, 0, perpendicular);
  CHECK((perpendicular[0] == pt(50, 100)));
  CHECK((perpendicular[1] == pt(400, 950)));

  PodVector<scav_point> disjoint{ pt(100, 92), pt(400, 908) };
  ortho_align_attachments(nets, apart, seats_of(nets), 8, 16, 0, disjoint);
  CHECK((disjoint[0] == pt(100, 92)));
  CHECK((disjoint[1] == pt(400, 908)));

  PodVector<RouteNet> const threaded{ { .src = pt(50, 50),
                                        .dst = pt(450, 950),
                                        .src_obstacle = 0,
                                        .dst_obstacle = 1,
                                        .waypoint_off = 0,
                                        .waypoint_len = 1 } };
  PodVector<scav_point> corridor{ pt(100, 50), pt(400, 950) };
  ortho_align_attachments(threaded, apart, seats_of(threaded), 8, 16, 0, corridor);
  CHECK((corridor[0] == pt(100, 50)));
  CHECK((corridor[1] == pt(400, 950)));

  // An inscribed end keeps its midpoint seat and the other end aligns to it.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 300), rect(400, 100, 100, 300) };
  PodVector<uint8_t> const inscribed{ 1, 0 };
  PodVector<RouteNet> const from_glyph{
    { .src = pt(50, 150), .dst = pt(450, 250), .src_obstacle = 0, .dst_obstacle = 1 },
  };
  PodVector<scav_point> glyph{ pt(100, 150), pt(400, 290) };
  ortho_align_attachments(from_glyph,
                          boxes,
                          seats_of(from_glyph, inscribed),
                          8,
                          16,
                          0,
                          glyph);
  CHECK((glyph[0] == pt(100, 150)));
  CHECK((glyph[1] == pt(400, 150)));
}

TEST_CASE("ortho: perpendicular faces seat their net's one corner clear of both boxes") {
  // A bar's bottom face to the left face of a box level with the bar.
  PodVector<scav_rect> const boxes{ rect(0, 800, 960, 64), rect(1248, 800, 896, 640) };
  PodVector<RouteNet> const nets{
    { .src = pt(480, 832), .dst = pt(1696, 1120), .src_obstacle = 0, .dst_obstacle = 1 },
  };
  PodVector<scav_point> at{ pt(864, 864), pt(1248, 896) };
  ortho_align_attachments(nets, boxes, seats_of(nets), 96, 128, 0, at);
  CHECK((at[0] == pt(864, 864)));   // already 128 left of the arrival face
  CHECK((at[1] == pt(1248, 992)));  // 128 below the bar

  // The departure moves along its face when it sits too near the arrival face's line.
  PodVector<scav_rect> const offset{ rect(0, 0, 400, 100), rect(300, 300, 200, 200) };
  PodVector<RouteNet> const down{
    { .src = pt(200, 50), .dst = pt(400, 400), .src_obstacle = 0, .dst_obstacle = 1 },
  };
  PodVector<scav_point> moved{ pt(304, 100), pt(300, 396) };
  ortho_align_attachments(down, offset, seats_of(down), 96, 128, 0, moved);
  CHECK((moved[0] == pt(172, 100)));
  CHECK((moved[1] == pt(300, 396)));

  // A face whose run cannot hold the corner leaves both ends.
  PodVector<scav_rect> const short_box{ rect(0, 800, 960, 64), rect(1248, 800, 896, 150) };
  PodVector<scav_point> kept{ pt(864, 864), pt(1248, 896) };
  ortho_align_attachments(nets, short_box, seats_of(nets), 96, 128, 0, kept);
  CHECK((kept[0] == pt(864, 864)));
  CHECK((kept[1] == pt(1248, 896)));

  // A corner that would bring an end within the pitch of another end on its face leaves
  // both ends; one farther than the pitch does not stop it.
  PodVector<RouteNet> const shared{
    { .src = pt(480, 832), .dst = pt(1696, 1120), .src_obstacle = 0, .dst_obstacle = 1 },
    { .src = pt(1000, 1200), .dst = pt(1696, 1120), .dst_obstacle = 1 },
  };
  PodVector<scav_point> near{ pt(864, 864),
                              pt(1248, 896),
                              pt(1000, 1200),
                              pt(1248, 1200) };
  ortho_align_attachments(shared, boxes, seats_of(shared), 96, 128, 269, near);
  CHECK((near[0] == pt(864, 864)));
  CHECK((near[1] == pt(1248, 896)));  // 992 lies 208 from the seat at 1200
  PodVector<scav_point> far{ pt(864, 864), pt(1248, 896), pt(1000, 1300), pt(1248, 1300) };
  ortho_align_attachments(shared, boxes, seats_of(shared), 96, 128, 269, far);
  CHECK((far[1] == pt(1248, 992)));  // 308 from the seat at 1300
}

TEST_CASE("ortho: two boxes' seats a hair apart are pushed to the pitch") {
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 400),
                                    rect(0, 500, 100, 400),
                                    rect(900, 0, 100, 400),
                                    rect(900, 500, 100, 400) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 200), .dst = pt(950, 200), .src_obstacle = 0, .dst_obstacle = 2 },
    { .src = pt(50, 700), .dst = pt(950, 700), .src_obstacle = 1, .dst_obstacle = 3 },
  };
  // Two straight runs the length of the frame, 120 apart against a 200 pitch.
  PodVector<scav_point> at{ pt(100, 390), pt(900, 390), pt(100, 510), pt(900, 510) };
  ortho_separate_attachments(nets, boxes, seats_of(nets), aims(nets), 8, 200, at);
  CHECK((at[2].y - at[0].y) >= 200);
  // Each run is still one straight line.
  CHECK(at[0].y == at[1].y);
  CHECK(at[2].y == at[3].y);
  // Each moved along its own face and stayed on it.
  CHECK(at[0].x == 100);
  CHECK(at[2].x == 100);
  CHECK(at[0].y > 0);
  CHECK(at[2].y < 900);
}

TEST_CASE("ortho: a pair already a pitch apart, or crossing, is left alone") {
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 400),
                                    rect(0, 500, 100, 400),
                                    rect(900, 0, 100, 900) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 200), .dst = pt(950, 450), .src_obstacle = 0, .dst_obstacle = 2 },
    { .src = pt(50, 700), .dst = pt(950, 450), .src_obstacle = 1, .dst_obstacle = 2 },
  };
  PodVector<scav_point> far{ pt(100, 100), pt(900, 100), pt(100, 800), pt(900, 800) };
  PodVector<scav_point> const held{ far };
  ortho_separate_attachments(nets, boxes, seats_of(nets), aims(nets), 8, 200, far);
  for (uint32_t i = 0; i < far.size(); ++i) { CHECK((far[i] == held[i])); }

  // Legs with disjoint x spans, 100..300 and 700..900, keep their seats.
  PodVector<scav_rect> const apart{ rect(0, 0, 100, 400),
                                    rect(600, 0, 100, 400),
                                    rect(300, 0, 100, 400),
                                    rect(900, 0, 100, 400) };
  PodVector<RouteNet> const past{
    { .src = pt(50, 200), .dst = pt(350, 200), .src_obstacle = 0, .dst_obstacle = 2 },
    { .src = pt(650, 210), .dst = pt(950, 210), .src_obstacle = 1, .dst_obstacle = 3 },
  };
  PodVector<scav_point> ends{ pt(100, 200), pt(300, 200), pt(700, 210), pt(900, 210) };
  PodVector<scav_point> const kept{ ends };
  ortho_separate_attachments(past, apart, seats_of(past), aims(past), 8, 200, ends);
  for (uint32_t i = 0; i < ends.size(); ++i) { CHECK((ends[i] == kept[i])); }
}

TEST_CASE("ortho: a fan's far ends are not pushed apart") {
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 400),
                                    rect(0, 500, 100, 400),
                                    rect(900, 0, 100, 900) };
  PodVector<RouteNet> const fan{
    { .src = pt(50, 200), .dst = pt(950, 450), .src_obstacle = 0, .dst_obstacle = 2 },
    { .src = pt(50, 700), .dst = pt(950, 450), .src_obstacle = 1, .dst_obstacle = 2 },
  };
  PodVector<scav_point> at{ pt(100, 390), pt(900, 390), pt(100, 510), pt(900, 510) };
  PodVector<scav_point> const held{ at };
  // Both arrivals are at box 2; the legs run 120 apart against a 200 pitch.
  ortho_separate_attachments(fan, boxes, seats_of(fan), aims(fan), 8, 200, at);
  for (uint32_t i = 0; i < at.size(); ++i) { CHECK((at[i] == held[i])); }
}

TEST_CASE("ortho: separating a pair at one box moves whole nets, not seats") {
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 400), rect(900, 0, 100, 400) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 200), .dst = pt(950, 200), .src_obstacle = 0, .dst_obstacle = 1 },
    { .src = pt(950, 200), .dst = pt(50, 200), .src_obstacle = 1, .dst_obstacle = 0 },
  };
  // Both nets start straight on y = 200, stacked at both boxes.
  PodVector<scav_point> at{ pt(100, 200), pt(900, 200), pt(900, 200), pt(100, 200) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 0, at);

  // Separated at both boxes.
  CHECK(at[0].y != at[3].y);
  CHECK(at[1].y != at[2].y);
  // Each net is still one straight segment.
  CHECK(at[0].y == at[1].y);
  CHECK(at[2].y == at[3].y);
  // Each stayed on its own face.
  CHECK(at[0].x == 100);
  CHECK(at[3].x == 100);
  CHECK(at[1].x == 900);
  CHECK(at[2].x == 900);
}

TEST_CASE("ortho: the separation never seats an end on another seat of its face") {
  // Net 1's arrival on box 0, pushed down off net 2's leg, would land on net 0's.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400),
                                    rect(0, 80, 100, 40),
                                    rect(-200, 90, 100, 40),
                                    rect(200, 110, 100, 100),
                                    rect(700, 110, 100, 100) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 100), .dst = pt(1200, 200), .src_obstacle = 1, .dst_obstacle = 0 },
    { .src = pt(-150, 110), .dst = pt(1200, 200), .src_obstacle = 2, .dst_obstacle = 0 },
    { .src = pt(250, 160), .dst = pt(750, 160), .src_obstacle = 3, .dst_obstacle = 4 },
  };
  PodVector<scav_point> at{ pt(100, 100),  pt(1000, 100), pt(-100, 110),
                            pt(1000, 110), pt(300, 120),  pt(700, 120) };
  ortho_separate_attachments(nets, boxes, seats_of(nets), aims(nets), 8, 30, at);
  CHECK((at[1] == pt(1000, 100)));
  CHECK(at[3].y != at[1].y);
}

TEST_CASE("ortho: a far end that cannot follow keeps its seat and takes the bend") {
  // Box 1 is an inscribed glyph: one seat per face.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 400), rect(900, 0, 100, 400) };
  PodVector<uint8_t> const glyph{ 0, 1 };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 200), .dst = pt(950, 200), .src_obstacle = 0, .dst_obstacle = 1 },
    { .src = pt(950, 200), .dst = pt(50, 200), .src_obstacle = 1, .dst_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(100, 200), pt(900, 200), pt(900, 200), pt(100, 200) };
  ortho_spread_attachments(boxes, seats_of(nets, glyph), aims(nets), 8, 0, at);

  CHECK(at[0].y != at[3].y);  // separated at the box that can
  CHECK(at[1].y == at[2].y);  // and the glyph keeps its one seat
  CHECK(at[1].y == 200);
}

TEST_CASE(
    "ortho: arrivals sharing a seat part in the order their aims lie along the face") {
  // Three arrivals on one point of the left face take a seat each, a step apart about it.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 100), rect(-1000, 0, 100, 100) };
  PodVector<RouteNet> const nets{
    { .src = pt(-900, 10), .dst = pt(50, 50), .src_obstacle = 1, .dst_obstacle = 0 },
    { .src = pt(-900, 90), .dst = pt(50, 50), .src_obstacle = 1, .dst_obstacle = 0 },
    { .src = pt(-900, 50), .dst = pt(50, 50), .src_obstacle = 1, .dst_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(-900, 10), pt(0, 50),    pt(-900, 90),
                            pt(0, 50),    pt(-900, 50), pt(0, 50) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 0, at);
  CHECK((at[1] == pt(0, 42)));
  CHECK((at[5] == pt(0, 50)));
  CHECK((at[3] == pt(0, 58)));
}

TEST_CASE(
    "ortho: arrivals clamped to a face's end part inward, the nearest aim outermost") {
  // `fanin`'s shape: three aims below and left of the bottom face, one above the next.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 200) };
  PodVector<RouteNet> const nets{
    { .src = pt(500, 700), .dst = pt(1200, 100), .dst_obstacle = 0 },
    { .src = pt(500, 300), .dst = pt(1200, 100), .dst_obstacle = 0 },
    { .src = pt(500, 500), .dst = pt(1200, 100), .dst_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(500, 700),  pt(1008, 200), pt(500, 300),
                            pt(1008, 200), pt(500, 500),  pt(1008, 200) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 0, at);
  CHECK((at[3] == pt(1008, 200)));  // the nearest aim
  CHECK((at[5] == pt(1016, 200)));
  CHECK((at[1] == pt(1024, 200)));
}

namespace {

// Routes laid end to end, one per net, as `RouteOutput` keeps them.
struct Laid {
  PodVector<scav_point> points;
  PodVector<scav_span> spans;
};

Laid laid_of(std::vector<PodVector<scav_point>> const &routes) {
  Laid l;
  for (PodVector<scav_point> const &route : routes) {
    l.spans.push_back({ .off = static_cast<uint32_t>(l.points.size()),
                        .len = static_cast<uint32_t>(route.size()) });
    for (scav_point const &at : route) { l.points.push_back(at); }
  }
  return l;
}

// `n` nets arriving at box 0 from no box.
PodVector<RouteNet> into_box(uint32_t n) {
  PodVector<RouteNet> nets(n);
  for (RouteNet &net : nets) { net.dst_obstacle = 0; }
  return nets;
}

PodVector<scav_point> route_of(Laid const &l, uint32_t net) {
  scav_span const s{ l.spans[net] };
  return { l.points.begin() + s.off, l.points.begin() + s.off + s.len };
}

}  // namespace

TEST_CASE(
    "ortho: arrivals from below take seats outward in the order their last bends near") {
  // Both come up from below to the left face; net 1's leg up, nearer the face, crosses
  // net 0's run in until net 1 takes the seat further down.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400) };
  Laid l{ laid_of({ { pt(800, 900), pt(800, 220), pt(1000, 220) },
                    { pt(900, 800), pt(900, 180), pt(1000, 180) } }) };
  PodVector<scav_point> at{ pt(800, 900), pt(1000, 220), pt(900, 800), pt(1000, 180) };
  ortho_order_attachments(into_box(2), boxes, 8, { 1, 3, INVALID }, l.points, l.spans, at);
  check_points(route_of(l, 0), { pt(800, 900), pt(800, 180), pt(1000, 180) });
  check_points(route_of(l, 1), { pt(900, 800), pt(900, 220), pt(1000, 220) });
  CHECK((at[1] == pt(1000, 180)));
  CHECK((at[3] == pt(1000, 220)));
}

TEST_CASE("ortho: arrivals from both sides part to their own sides, nearest outermost") {
  // Nets 0 and 1 come down from above, net 2 up from below; seats in the wrong order.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400) };
  Laid l{ laid_of({ { pt(700, -500), pt(700, 220), pt(1000, 220) },
                    { pt(900, -400), pt(900, 180), pt(1000, 180) },
                    { pt(800, 900), pt(800, 140), pt(1000, 140) } }) };
  PodVector<scav_point> at{ pt(700, -500), pt(1000, 220), pt(900, -400),
                            pt(1000, 180), pt(800, 900),  pt(1000, 140) };
  ortho_order_attachments(into_box(3),
                          boxes,
                          8,
                          { 1, 3, 5, INVALID },
                          l.points,
                          l.spans,
                          at);
  CHECK(at[3].y == 140);  // from above, nearest: the top seat
  CHECK(at[1].y == 180);
  CHECK(at[5].y == 220);  // from below: the bottom seat
  check_points(route_of(l, 2), { pt(800, 900), pt(800, 220), pt(1000, 220) });
}

TEST_CASE(
    "ortho: of two legs down one line, the one led in from the face side seats first") {
  // Both come down x=900 to the left face; net 1's leg in starts nearer the face, so
  // nudging puts its leg nearer, and it takes the upper seat or crosses net 0's run in.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400) };
  Laid l{ laid_of({ { pt(500, -600), pt(900, -600), pt(900, 150), pt(1000, 150) },
                    { pt(980, -300), pt(900, -300), pt(900, 250), pt(1000, 250) } }) };
  PodVector<scav_point> at{ pt(500, -600), pt(1000, 150), pt(980, -300), pt(1000, 250) };
  ortho_order_attachments(into_box(2), boxes, 8, { 1, 3, INVALID }, l.points, l.spans, at);
  CHECK(at[3].y == 150);
  CHECK(at[1].y == 250);
}

TEST_CASE("ortho: a straight arrival keeps its seat and the others order around it") {
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400) };
  Laid l{ laid_of({ { pt(900, 800), pt(900, 180), pt(1000, 180) },
                    { pt(200, 200), pt(1000, 200) },
                    { pt(800, 900), pt(800, 220), pt(1000, 220) } }) };
  PodVector<scav_point> at{ pt(900, 800),  pt(1000, 180), pt(200, 200),
                            pt(1000, 200), pt(800, 900),  pt(1000, 220) };
  ortho_order_attachments(into_box(3),
                          boxes,
                          8,
                          { 1, 3, 5, INVALID },
                          l.points,
                          l.spans,
                          at);
  CHECK(at[3].y == 200);
  CHECK(at[1].y == 220);
  CHECK(at[5].y == 180);
}

TEST_CASE("ortho: a group is left whole when one reseated leg would enter a box") {
  // Net 0's run in at y=180 would pass through the box at x=850.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400), rect(850, 170, 30, 20) };
  Laid l{ laid_of({ { pt(800, 900), pt(800, 220), pt(1000, 220) },
                    { pt(900, 800), pt(900, 180), pt(1000, 180) } }) };
  Laid const before{ l };
  PodVector<scav_point> at{ pt(800, 900), pt(1000, 220), pt(900, 800), pt(1000, 180) };
  ortho_order_attachments(into_box(2), boxes, 8, { 1, 3, INVALID }, l.points, l.spans, at);
  check_points(l.points, before.points);
  CHECK((at[1] == pt(1000, 220)));
}

TEST_CASE("ortho: a group is left whole when one reseated leg would run along a box") {
  // Net 0's run in at y=180 would lie on the top edge of the box at x=850.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400), rect(850, 180, 30, 20) };
  Laid l{ laid_of({ { pt(800, 900), pt(800, 220), pt(1000, 220) },
                    { pt(900, 800), pt(900, 180), pt(1000, 180) } }) };
  Laid const before{ l };
  PodVector<scav_point> at{ pt(800, 900), pt(1000, 220), pt(900, 800), pt(1000, 180) };
  ortho_order_attachments(into_box(2), boxes, 8, { 1, 3, INVALID }, l.points, l.spans, at);
  check_points(l.points, before.points);
}

TEST_CASE("ortho: a group is left whole when a first leg would end inside its ring") {
  // Net 1 leaves the top of box 1 at y=230; reseated at y=220 its first leg is 10 long.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400), rect(860, 230, 80, 40) };
  PodVector<RouteNet> nets{ into_box(2) };
  nets[1].src_obstacle = 1;
  Laid l{ laid_of({ { pt(800, 900), pt(800, 220), pt(1000, 220) },
                    { pt(900, 230), pt(900, 180), pt(1000, 180) } }) };
  Laid const before{ l };
  PodVector<scav_point> at{ pt(800, 900), pt(1000, 220), pt(900, 230), pt(1000, 180) };
  ortho_order_attachments(nets, boxes, 16, { 1, 3, INVALID }, l.points, l.spans, at);
  check_points(l.points, before.points);
}

TEST_CASE(
    "ortho: departures down from a face take seats outward in the order their bends "
    "near") {
  // Both leave the left face and go down; net 1's leg down, nearer the face, crosses net
  // 0's run out until net 1 takes the seat further down.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400) };
  PodVector<RouteNet> nets(2);
  for (RouteNet &net : nets) { net.src_obstacle = 0; }
  Laid l{ laid_of({ { pt(1000, 220), pt(800, 220), pt(800, 900) },
                    { pt(1000, 180), pt(900, 180), pt(900, 800) } }) };
  PodVector<scav_point> at{ pt(1000, 220), pt(800, 900), pt(1000, 180), pt(900, 800) };
  ortho_order_attachments(nets, boxes, 8, { 0, 2, INVALID }, l.points, l.spans, at);
  check_points(route_of(l, 0), { pt(1000, 180), pt(800, 180), pt(800, 900) });
  check_points(route_of(l, 1), { pt(1000, 220), pt(900, 220), pt(900, 800) });
  CHECK((at[0] == pt(1000, 180)));
  CHECK((at[2] == pt(1000, 220)));
}

TEST_CASE("ortho: a round trip turning one corner each is seated so it does not cross") {
  // Box 1 lies below and right of box 0: out of 0's right face, into 1's top, and back.
  // Seated by direction alone the pair's legs cross; reseated, net 0 rounds net 1.
  PodVector<scav_rect> const boxes{ rect(0, 0, 400, 400), rect(600, 600, 400, 400) };
  PodVector<RouteNet> const nets{
    { .src = pt(200, 200), .dst = pt(800, 800), .src_obstacle = 0, .dst_obstacle = 1 },
    { .src = pt(800, 800), .dst = pt(200, 200), .src_obstacle = 1, .dst_obstacle = 0 },
  };
  Laid l{ laid_of({ { pt(400, 180), pt(780, 180), pt(780, 600) },
                    { pt(820, 600), pt(820, 220), pt(400, 220) } }) };
  PodVector<scav_point> at{ pt(400, 180), pt(780, 600), pt(820, 600), pt(400, 220) };
  ortho_order_attachments(nets,
                          boxes,
                          8,
                          { 0, 3, INVALID, 1, 2, INVALID },
                          l.points,
                          l.spans,
                          at);
  check_points(route_of(l, 0), { pt(400, 220), pt(780, 220), pt(780, 600) });
  check_points(route_of(l, 1), { pt(820, 600), pt(820, 180), pt(400, 180) });
  CHECK((at[0] == pt(400, 220)));
  CHECK((at[3] == pt(400, 180)));
}

TEST_CASE("ortho: arrivals that crowd a short face part evenly between its insets") {
  // Twelve arrivals at one point of a 100-long face with 20-unit corners: 60 to seat in.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 100), rect(-1000, -500, 100, 1100) };
  PodVector<int32_t> const corner{ 20, 0 };
  PodVector<RouteNet> nets;
  PodVector<scav_point> at;
  nets.reserve(12);
  at.reserve(24);
  for (int32_t k = 0; k < 12; ++k) {
    nets.push_back({ .src = pt(-950, -400 + (k * 80)),
                     .dst = pt(50, 50),
                     .src_obstacle = 1,
                     .dst_obstacle = 0 });
    at.push_back(pt(-900, -400 + (k * 80)));
    at.push_back(pt(0, 50));
  }
  ortho_spread_attachments(boxes, seats_of(nets, {}, corner), aims(nets), 8, 24, at);
  PodVector<int32_t> ys(12);
  for (uint32_t k = 0; k < 12; ++k) { ys[k] = at[(2 * k) + 1].y; }
  std::ranges::sort(ys);
  CHECK(ys.front() >= 20);
  CHECK(ys.back() <= 80);
  for (uint32_t k = 1; k < ys.size(); ++k) {
    CAPTURE(k);
    CHECK((ys[k] - ys[k - 1]) == 5);
  }
}

TEST_CASE(
    "ortho: departures sharing a seat part in the order their aims lie along the face") {
  // Three departures from one point of the left face take a seat each, a step apart.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 100) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 50), .dst = pt(-900, 90), .src_obstacle = 0 },
    { .src = pt(50, 50), .dst = pt(-900, 10), .src_obstacle = 0 },
    { .src = pt(50, 50), .dst = pt(-900, 30), .src_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(0, 50),    pt(-900, 90), pt(0, 50),
                            pt(-900, 10), pt(0, 50),    pt(-900, 30) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 0, at);
  CHECK((at[2] == pt(0, 42)));
  CHECK((at[4] == pt(0, 50)));
  CHECK((at[0] == pt(0, 58)));
}

TEST_CASE("ortho: departures beside a port's level seat each take a step of their own") {
  // A departure to a port level with the shared point stays; two more step off it.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 500) };
  PodVector<RouteNet> const nets{
    { .src = pt(1200, 200), .dst = pt(-500, 200), .src_obstacle = 0 },
    { .src = pt(1200, 200), .dst = pt(-500, 900), .src_obstacle = 0 },
    { .src = pt(1200, 200), .dst = pt(-500, 950), .src_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(1000, 200), pt(-500, 200), pt(1000, 200),
                            pt(-500, 900), pt(1000, 200), pt(-500, 950) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 100, at);
  CHECK(at[0].y == 200);
  CHECK(at[2].y == 300);
  CHECK(at[4].y == 400);
}

TEST_CASE("ortho: a leaning net seats its leg at the lower end of the shared run") {
  // Two boxes stacked, the lower one starting under the upper.
  PodVector<scav_rect> const boxes{ rect(800, 0, 1204, 653), rect(800, 1306, 1434, 653) };
  PodVector<int32_t> const arcs{ 81, 81 };
  RouteNet const down{ .src = pt(1402, 326),
                       .dst = pt(1517, 1632),
                       .src_obstacle = 0,
                       .dst_obstacle = 1 };
  RouteNet leaning{ down };
  leaning.lean = 1;
  auto const seat = [&](RouteNet const &net) {
    PodVector<scav_point> at{ pt(1402, 653), pt(1517, 1306) };
    ortho_align_attachments({ net }, boxes, seats_of({ net }, {}, arcs), 8, 16, 0, at);
    CHECK(at[0].x == at[1].x);
    return at[0].x;
  };
  CHECK(seat(down) == 1459);    // halfway between the centres
  CHECK(seat(leaning) == 881);  // one arc past both boxes' leading corners

  // The reverse net leans to the same end.
  RouteNet up{ .src = pt(1517, 1632),
               .dst = pt(1402, 326),
               .src_obstacle = 1,
               .dst_obstacle = 0 };
  up.lean = 1;
  PodVector<scav_point> back{ pt(1517, 1306), pt(1402, 653) };
  ortho_align_attachments({ up }, boxes, seats_of({ up }, {}, arcs), 8, 16, 0, back);
  CHECK((back[0] == pt(881, 1306)));
  CHECK((back[1] == pt(881, 653)));
}

TEST_CASE("ortho: a port's level seat keeps its point and a pseudostate's moves off it") {
  // A port's arrival and an initial dot's share one point of box 0's leading face.
  // The port's own point is the net's `src`; its seat is its aim.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400), rect(500, 150, 100, 100) };
  PodVector<uint8_t> const glyph{ 0, 1 };
  auto const spread = [&](int32_t port_y) {
    PodVector<RouteNet> const nets{
      { .src = pt(0, port_y), .dst = pt(1200, 200), .dst_obstacle = 0 },
      { .src = pt(550, 200), .dst = pt(1200, 200), .src_obstacle = 1, .dst_obstacle = 0 },
    };
    PodVector<scav_point> at{ pt(1200, 200), pt(1000, 200), pt(600, 200), pt(1000, 200) };
    ortho_spread_attachments(boxes, seats_of(nets, glyph), aims(nets), 8, 100, at);
    return at;
  };
  PodVector<scav_point> const level{ spread(200) };
  CHECK((level[1] == pt(1000, 200)));
  CHECK((level[3] == pt(1000, 100)));  // a whole pitch off the port
  CHECK((level[2] == pt(600, 200)));

  // A port not level with its seat steps a pitch off the pseudostate's straight arrow.
  PodVector<scav_point> const off{ spread(50) };
  CHECK((off[1] == pt(1000, 100)));
  CHECK((off[3] == pt(1000, 200)));
}

TEST_CASE("ortho: a departure on a port's level seat takes the whole step") {
  // An arrival from a port and a departure to a box share a point.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400), rect(0, 600, 400, 400) };
  PodVector<RouteNet> const nets{
    { .src = pt(-500, 200), .dst = pt(1200, 200), .dst_obstacle = 0 },
    { .src = pt(1200, 200), .dst = pt(200, 800), .src_obstacle = 0, .dst_obstacle = 1 },
  };
  PodVector<scav_point> at{ pt(1200, 200), pt(1000, 200), pt(1000, 200), pt(200, 600) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 100, at);
  CHECK((at[1] == pt(1000, 200)));
  CHECK((at[2] == pt(1000, 300)));
}

TEST_CASE(
    "ortho: a step past the face's corner off a port's level seat goes the other way") {
  // The shared point is the left face's last seat; the departure's own direction
  // clamps back onto it.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400) };
  PodVector<RouteNet> const nets{
    { .src = pt(-500, 392), .dst = pt(1200, 200), .dst_obstacle = 0 },
    { .src = pt(1200, 200), .dst = pt(-500, 900), .src_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(-500, 392), pt(1000, 392), pt(1000, 392), pt(-500, 900) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 100, at);
  CHECK((at[1] == pt(1000, 392)));
  CHECK((at[2] == pt(1000, 292)));
}

TEST_CASE("ortho: a port's seat is level with its waypoint, not with the port past it") {
  // An arrival whose leg runs from a waypoint shares a seat with a departure.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400) };
  auto const spread = [&](scav_point port, scav_point waypoint) {
    PodVector<RouteNet> const nets{
      { .src = port, .dst = pt(1200, 200), .dst_obstacle = 0, .waypoint_len = 1 },
      { .src = pt(1200, 200), .dst = pt(-500, 900), .src_obstacle = 0 },
    };
    PodVector<scav_point> const toward{ waypoint, waypoint, pt(-500, 900), pt(1200, 200) };
    PodVector<scav_point> at{ waypoint, pt(1000, 200), pt(1000, 200), pt(-500, 900) };
    ortho_spread_attachments(boxes, seats_of(nets), toward, 8, 100, at);
    return std::pair<int32_t, int32_t>{ at[1].y, at[2].y };
  };
  // Level with the waypoint: the arrival stays and the departure takes the step.
  CHECK((spread(pt(-500, 50), pt(500, 200)) == std::pair<int32_t, int32_t>{ 200, 300 }));
  // Level with the port only: the two split the step.
  CHECK((spread(pt(-500, 200), pt(500, 50)) == std::pair<int32_t, int32_t>{ 150, 250 }));
}

TEST_CASE("ortho: a port's level leg stays and the leg beside it takes the shortfall") {
  // A port's leg into box 0 at y = 390, and a leg from box 2 to box 1 at y = 510.
  // The port end sits at its aim, box 0's centre.
  PodVector<scav_rect> const boxes{ rect(900, 0, 100, 400),
                                    rect(1100, 500, 100, 400),
                                    rect(0, 500, 100, 400) };
  PodVector<RouteNet> const nets{
    { .src = pt(-500, 390), .dst = pt(950, 200), .dst_obstacle = 0 },
    { .src = pt(50, 700), .dst = pt(1150, 700), .src_obstacle = 2, .dst_obstacle = 1 },
  };
  PodVector<scav_point> at{ pt(950, 200), pt(900, 390), pt(100, 510), pt(1100, 510) };
  ortho_separate_attachments(nets, boxes, seats_of(nets), aims(nets), 8, 200, at);
  CHECK(at[1].y == 390);
  CHECK(at[3].y == 590);
  CHECK(at[2].y == at[3].y);
}

TEST_CASE("ortho: a port's leg is level with its waypoint, not with the port past it") {
  // The same two legs, the port's run from a waypoint.
  PodVector<scav_rect> const boxes{ rect(900, 0, 100, 400),
                                    rect(1100, 500, 100, 400),
                                    rect(0, 500, 100, 400) };
  auto const separate = [&](scav_point port, scav_point waypoint) {
    PodVector<RouteNet> const nets{
      { .src = port, .dst = pt(950, 200), .dst_obstacle = 0, .waypoint_len = 1 },
      { .src = pt(50, 700), .dst = pt(1150, 700), .src_obstacle = 2, .dst_obstacle = 1 },
    };
    PodVector<scav_point> const toward{ waypoint, waypoint, pt(1150, 700), pt(50, 700) };
    PodVector<scav_point> at{ waypoint, pt(900, 390), pt(100, 510), pt(1100, 510) };
    ortho_separate_attachments(nets, boxes, seats_of(nets), toward, 8, 200, at);
    return at;
  };
  PodVector<scav_point> const level{ separate(pt(-500, 100), pt(500, 390)) };
  CHECK(level[1].y == 390);
  CHECK(level[3].y == 590);
  PodVector<scav_point> const bent{ separate(pt(-500, 390), pt(500, 100)) };
  CHECK(bent[1].y < 390);  // takes its half of the shortfall
}

TEST_CASE("ortho: a face with no room for the seats leaves them where they are") {
  // A 4-wide box `h` high: a departure and an arrival on one point of its right face.
  auto const run = [](int32_t h, int32_t clear) {
    PodVector<scav_rect> const boxes{ rect(0, 0, 4, h) };
    PodVector<RouteNet> const nets{
      { .src = pt(2, h / 2), .dst = pt(900, 0), .src_obstacle = 0 },
      { .src = pt(900, h), .dst = pt(2, h / 2), .dst_obstacle = 0 },
    };
    PodVector<scav_point> at{ pt(4, h / 2), pt(900, 0), pt(900, h), pt(4, h / 2) };
    ortho_spread_attachments(boxes, seats_of(nets), aims(nets), clear, 0, at);
    return std::pair<scav_point, scav_point>{ at[0], at[3] };
  };

  // A two-unit face: the step, `len / 3`, is zero.
  CHECK((run(2, 8).first == pt(4, 1)));
  CHECK((run(2, 8).second == pt(4, 1)));
  // A four-unit face: step 1, inset 2 each side; both seats clamp to y = 2.
  CHECK((run(4, 8).first == pt(4, 2)));
  CHECK((run(4, 8).second == pt(4, 2)));
  // A 64-unit face with the same pair separates them.
  CHECK((run(64, 8).first == pt(4, 28)));
  CHECK((run(64, 8).second == pt(4, 36)));
}

TEST_CASE("ortho: seats are spread a pitch apart where the face has room for one") {
  // Two facing boxes and a net each way, aligned on one line at both, with the
  // clearance far below the pitch.
  auto const run = [](int32_t h, int32_t pitch) {
    PodVector<scav_rect> const boxes{ rect(0, 0, 100, h), rect(900, 0, 100, h) };
    PodVector<RouteNet> const nets{
      { .src = pt(50, h / 2),
        .dst = pt(950, h / 2),
        .src_obstacle = 0,
        .dst_obstacle = 1 },
      { .src = pt(950, h / 2),
        .dst = pt(50, h / 2),
        .src_obstacle = 1,
        .dst_obstacle = 0 },
    };
    PodVector<scav_point> at{ pt(100, h / 2),
                              pt(900, h / 2),
                              pt(900, h / 2),
                              pt(100, h / 2) };
    ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, pitch, at);
    CHECK(at[0].y == at[1].y);
    CHECK(at[2].y == at[3].y);
    return std::pair<int32_t, int32_t>{ at[0].y, at[3].y };
  };

  // Room: a pitch apart about the shared line.
  CHECK((run(600, 192) == std::pair<int32_t, int32_t>{ 204, 396 }));
  // A pitch below the clearance spreads by the clearance.
  CHECK((run(600, 0) == std::pair<int32_t, int32_t>{ 296, 304 }));
  // Just room: a 208-unit face seats on 8 .. 200, one pitch.
  CHECK((run(208, 192) == std::pair<int32_t, int32_t>{ 8, 200 }));
  // One unit short, and shorter still: as far apart as the run between the insets holds.
  CHECK((run(207, 192) == std::pair<int32_t, int32_t>{ 8, 199 }));
  CHECK((run(150, 192) == std::pair<int32_t, int32_t>{ 8, 142 }));
  CHECK((run(207, 0) == std::pair<int32_t, int32_t>{ 99, 107 }));
  // A two-unit face has no step to take, whatever the pitch.
  CHECK((run(2, 192) == std::pair<int32_t, int32_t>{ 1, 1 }));
}

TEST_CASE("ortho: a round trip at the end of its own face parts as one, a pitch apart") {
  // Aligned 5 from box 0's top corner, inside its 8 inset; box 1's face runs past it.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 400), rect(900, -500, 100, 1400) };
  PodVector<int32_t> const arcs{ 5, 5 };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 200), .dst = pt(950, 200), .src_obstacle = 0, .dst_obstacle = 1 },
    { .src = pt(950, 200), .dst = pt(50, 200), .src_obstacle = 1, .dst_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(100, 5), pt(900, 5), pt(900, 5), pt(100, 5) };
  ortho_spread_attachments(boxes, seats_of(nets, {}, arcs), aims(nets), 8, 100, at);
  CHECK(at[0].y == at[1].y);  // both straight
  CHECK(at[2].y == at[3].y);
  CHECK((at[3].y - at[0].y) == 100);
  CHECK(at[0].y == 8);  // the unit sits inside box 0's inset
}

TEST_CASE("ortho: a round trip at the end of the far face parts inside both faces") {
  // Box 0's face runs long; box 1's ends 8 past y = 392, and the pair is aligned at 360.
  PodVector<scav_rect> const boxes{ rect(0, -500, 100, 1400), rect(900, 0, 100, 400) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 200), .dst = pt(950, 200), .src_obstacle = 0, .dst_obstacle = 1 },
    { .src = pt(950, 200), .dst = pt(50, 200), .src_obstacle = 1, .dst_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(100, 360), pt(900, 360), pt(900, 360), pt(100, 360) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 100, at);
  CHECK(at[0].y == at[1].y);
  CHECK(at[2].y == at[3].y);
  CHECK((at[3].y - at[0].y) == 100);
  CHECK(at[3].y == 392);  // box 1's last seat
}

TEST_CASE(
    "ortho: a round trip whose faces share less than a pitch parts as far as both hold") {
  // The faces' runs overlap on 340..392, 52 units: both legs stay straight, 52 apart.
  PodVector<scav_rect> const boxes{ rect(0, 332, 100, 400), rect(900, 0, 100, 400) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 532), .dst = pt(950, 200), .src_obstacle = 0, .dst_obstacle = 1 },
    { .src = pt(950, 200), .dst = pt(50, 532), .src_obstacle = 1, .dst_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(100, 366), pt(900, 366), pt(900, 366), pt(100, 366) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 100, at);
  CHECK(at[0].y == at[1].y);
  CHECK(at[2].y == at[3].y);
  CHECK(at[0].y == 340);
  CHECK(at[3].y == 392);
}

TEST_CASE("ortho: seats on one face nearer than a pitch part to it, in their order") {
  // Three departures 2 and 33 apart on a 1,000-long face part a pitch apart about their
  // mean, the lowest staying lowest.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 1000) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 500), .dst = pt(900, 2000), .src_obstacle = 0 },
    { .src = pt(50, 502), .dst = pt(900, 2100), .src_obstacle = 0 },
    { .src = pt(50, 535), .dst = pt(900, 2200), .src_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(100, 500),  pt(900, 2000), pt(100, 502),
                            pt(900, 2100), pt(100, 535),  pt(900, 2200) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 100, at);
  CHECK(at[0].y == 412);
  CHECK(at[2].y == 512);
  CHECK(at[4].y == 612);
}

TEST_CASE("ortho: a seat near a port's level seat steps a pitch off it") {
  // A port's arrival level at 200 and a departure 30 below it on the same face.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400) };
  PodVector<RouteNet> const nets{
    { .src = pt(-500, 200), .dst = pt(1200, 200), .dst_obstacle = 0 },
    { .src = pt(1200, 200), .dst = pt(-500, 900), .src_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(-500, 200), pt(1000, 200), pt(1000, 230), pt(-500, 900) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 100, at);
  CHECK(at[1].y == 200);
  CHECK(at[2].y == 300);
}

TEST_CASE(
    "ortho: an arrow straight from a glyph keeps its seat and a seat near it steps off") {
  // An initial dot's arrow level with it at 200 and a box's arrival 50 below it.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 400, 400),
                                    rect(500, 150, 100, 100),
                                    rect(0, 600, 100, 100) };
  PodVector<uint8_t> const glyph{ 0, 1, 0 };
  PodVector<RouteNet> const nets{
    { .src = pt(550, 200), .dst = pt(1200, 200), .src_obstacle = 1, .dst_obstacle = 0 },
    { .src = pt(50, 650), .dst = pt(1200, 200), .src_obstacle = 2, .dst_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(600, 200), pt(1000, 200), pt(50, 600), pt(1000, 250) };
  ortho_spread_attachments(boxes, seats_of(nets, glyph), aims(nets), 8, 100, at);
  CHECK((at[1] == pt(1000, 200)));
  CHECK((at[3] == pt(1000, 300)));
}

TEST_CASE("ortho: a straight pair between a crowded face and a sparse one parts a pitch") {
  // Box 0's right face holds the pair and four more ends, 76 apart at most; box 1's left
  // face holds only the pair. The pair parts a pitch about its point, both legs straight,
  // and box 0's other ends part as evenly as the room either side of it holds them.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 400), rect(900, -300, 100, 1000) };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 200), .dst = pt(950, 200), .src_obstacle = 0, .dst_obstacle = 1 },
    { .src = pt(950, 200), .dst = pt(50, 200), .src_obstacle = 1, .dst_obstacle = 0 },
    { .src = pt(50, 200), .dst = pt(900, -900), .src_obstacle = 0 },
    { .src = pt(50, 200), .dst = pt(900, -800), .src_obstacle = 0 },
    { .src = pt(50, 200), .dst = pt(900, 1800), .src_obstacle = 0 },
    { .src = pt(50, 200), .dst = pt(900, 1900), .src_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(100, 200), pt(900, 200),  pt(900, 200), pt(100, 200),
                            pt(100, 8),   pt(900, -900), pt(100, 8),   pt(900, -800),
                            pt(100, 392), pt(900, 1800), pt(100, 392), pt(900, 1900) };
  ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 100, at);
  CHECK(at[0].y == at[1].y);
  CHECK(at[2].y == at[3].y);
  CHECK((at[3].y - at[0].y) == 100);
  PodVector<int32_t> ys{ at[0].y, at[3].y, at[4].y, at[6].y, at[8].y, at[10].y };
  std::ranges::sort(ys);
  CHECK(ys == PodVector<int32_t>{ 8, 79, 150, 250, 321, 392 });
}

TEST_CASE("ortho: a lone seat the alignment put inside the clearance inset stays") {
  // Aligned 5 from the corner on its arc; nothing near it on the face.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 400), rect(900, -500, 100, 1400) };
  PodVector<int32_t> const arcs{ 5, 5 };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 200), .dst = pt(950, 200), .src_obstacle = 0, .dst_obstacle = 1 },
    { .src = pt(50, 200), .dst = pt(950, 600), .src_obstacle = 0, .dst_obstacle = 1 },
  };
  PodVector<scav_point> at{ pt(100, 5), pt(900, 5), pt(100, 300), pt(900, 300) };
  ortho_spread_attachments(boxes, seats_of(nets, {}, arcs), aims(nets), 8, 100, at);
  CHECK(at[0].y == 5);
  CHECK(at[1].y == 5);
  CHECK(at[2].y == 300);
}

TEST_CASE("ortho: seats do not depend on the order the nets arrive in") {
  // Two leaving and two arriving on one seat, handed over in both orders.
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 100) };
  auto const run = [&boxes](bool flip) {
    PodVector<RouteNet> nets{
      { .src = pt(50, 50), .dst = pt(900, 10), .src_obstacle = 0 },
      { .src = pt(900, 20), .dst = pt(50, 50), .dst_obstacle = 0 },
      { .src = pt(50, 50), .dst = pt(900, 30), .src_obstacle = 0 },
      { .src = pt(900, 40), .dst = pt(50, 50), .dst_obstacle = 0 },
    };
    PodVector<scav_point> at{ pt(100, 50), pt(900, 10), pt(900, 20), pt(100, 50),
                              pt(100, 50), pt(900, 30), pt(900, 40), pt(100, 50) };
    if (flip) {
      PodVector<RouteNet> const rev{ nets[3], nets[2], nets[1], nets[0] };
      nets = rev;
      PodVector<scav_point> const back{ at[6], at[7], at[4], at[5],
                                        at[2], at[3], at[0], at[1] };
      at = back;
      ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 0, at);
      return PodVector<int32_t>{ at[6].y, at[5].y, at[2].y, at[1].y };
    }
    ortho_spread_attachments(boxes, seats_of(nets), aims(nets), 8, 0, at);
    return PodVector<int32_t>{ at[0].y, at[3].y, at[4].y, at[7].y };
  };
  PodVector<int32_t> const a{ run(false) };
  PodVector<int32_t> const b{ run(true) };
  CHECK(a == b);
  // The departures take a seat each, the arrivals one each above them, all about 50.
  CHECK(a == PodVector<int32_t>{ 38, 54, 46, 62 });
}

TEST_CASE("ortho: an equidistant escape is decided by the fixed side order") {
  // Point and target both at the centre: the tie goes to x, then to the left border.
  PodVector<scav_rect> const boxes{ rect(0, 0, 20, 20) };
  CHECK((ortho_escape(pt(10, 10), pt(10, 10), boxes) == pt(0, 10)));

  // Of two boxes containing the point, the innermost wins in either list order.
  PodVector<scav_rect> const nested{ rect(5, 5, 10, 10), rect(0, 0, 20, 20) };
  CHECK((ortho_escape(pt(10, 10), pt(100, 10), nested) == pt(15, 10)));
  PodVector<scav_rect> const other_way{ rect(0, 0, 20, 20), rect(5, 5, 10, 10) };
  CHECK((ortho_escape(pt(10, 10), pt(100, 10), other_way) == pt(15, 10)));

  // Equal areas: the first in list order wins.
  PodVector<scav_rect> const twins{ rect(0, 0, 20, 20), rect(2, 2, 20, 20) };
  CHECK((ortho_escape(pt(10, 10), pt(100, 10), twins) == pt(20, 10)));
}

// --- Polyline simplification ---

TEST_CASE("ortho: simplifying drops repeats and the middle of collinear runs") {
  PodVector<scav_point> to;

  ortho_simplify({}, to);
  CHECK(to.empty());

  ortho_simplify({ pt(0, 0) }, to);
  check_points(to, { pt(0, 0) });

  to.clear();
  ortho_simplify({ pt(0, 0), pt(0, 0), pt(0, 0) }, to);
  check_points(to, { pt(0, 0) });

  to.clear();
  ortho_simplify({ pt(0, 0), pt(5, 0), pt(9, 0) }, to);
  check_points(to, { pt(0, 0), pt(9, 0) });

  to.clear();
  ortho_simplify({ pt(0, 0), pt(0, 5), pt(0, 9) }, to);
  check_points(to, { pt(0, 0), pt(0, 9) });

  // A corner is a turn and survives.
  to.clear();
  ortho_simplify({ pt(0, 0), pt(5, 0), pt(5, 9) }, to);
  check_points(to, { pt(0, 0), pt(5, 0), pt(5, 9) });

  // A staircase is all corners.
  to.clear();
  ortho_simplify({ pt(0, 0), pt(2, 0), pt(2, 2), pt(4, 2), pt(4, 4) }, to);
  CHECK(to.size() == 5);

  // Doubling straight back collapses to one point.
  to.clear();
  ortho_simplify({ pt(0, 0), pt(5, 0), pt(0, 0) }, to);
  check_points(to, { pt(0, 0) });

  to.clear();
  ortho_simplify({ pt(0, 0), pt(0, 5), pt(0, 0) }, to);
  check_points(to, { pt(0, 0) });

  // Doubling back partway keeps the start and the end.
  to.clear();
  ortho_simplify({ pt(0, 0), pt(9, 0), pt(3, 0) }, to);
  check_points(to, { pt(0, 0), pt(3, 0) });
}

TEST_CASE("ortho: simplifying across two calls closes the seam between them") {
  // Appending a second hop drops the shared anchor when the route runs straight
  // through it.
  PodVector<scav_point> to;
  ortho_simplify({ pt(0, 0), pt(5, 0) }, to);
  ortho_simplify({ pt(5, 0), pt(9, 0) }, to);
  check_points(to, { pt(0, 0), pt(9, 0) });

  to.clear();
  ortho_simplify({ pt(0, 0), pt(5, 0) }, to);
  ortho_simplify({ pt(5, 0), pt(5, 4) }, to);
  check_points(to, { pt(0, 0), pt(5, 0), pt(5, 4) });
}

TEST_CASE("ortho: escaping a named box does not ask whether it contains the point") {
  scav_rect const r{ rect(10, 10, 20, 20) };
  CHECK((ortho_escape_box(pt(20, 20), pt(100, 20), r) == pt(30, 20)));
  CHECK((ortho_escape_box(pt(20, 20), pt(-100, 20), r) == pt(10, 20)));
  CHECK((ortho_escape_box(pt(20, 20), pt(20, -100), r) == pt(20, 10)));
  CHECK((ortho_escape_box(pt(20, 20), pt(20, 100), r) == pt(20, 30)));
  // A point already outside is still projected onto the named box.
  CHECK((ortho_escape_box(pt(20, 50), pt(100, 50), r) == pt(30, 50)));
  // Equidistant resolves left, right, top, bottom.
  CHECK((ortho_escape_box(pt(20, 20), pt(20, 20), r) == pt(10, 20)));
}

TEST_CASE("ortho: the separation the target lies outside on decides the axis") {
  // Targets outside both spans: the larger separation names the face.
  scav_rect const r{ rect(10, 10, 20, 20) };
  scav_point const centre{ pt(20, 20) };
  CHECK((ortho_escape_box(centre, pt(40, 35), r) == pt(30, 20)));  // 10 out on x, 5 on y
  CHECK((ortho_escape_box(centre, pt(35, 40), r) == pt(20, 30)));  // 5 out on x, 10 on y
  CHECK((ortho_escape_box(centre, pt(-10, 5), r) == pt(10, 20)));
  CHECK((ortho_escape_box(centre, pt(5, -10), r) == pt(20, 10)));
  // Equal separations go to x, the layering axis, on either diagonal.
  CHECK((ortho_escape_box(centre, pt(40, 40), r) == pt(30, 20)));
  CHECK((ortho_escape_box(centre, pt(0, 0), r) == pt(10, 20)));
}

TEST_CASE("ortho: a target inside a span is not outside it, border included") {
  scav_rect const r{ rect(10, 10, 20, 20) };
  scav_point const centre{ pt(20, 20) };
  // A target within the x span, border included, exits through a cap.
  CHECK((ortho_escape_box(centre, pt(10, 100), r) == pt(20, 30)));
  CHECK((ortho_escape_box(centre, pt(30, -100), r) == pt(20, 10)));
  // And the transpose: on the y span's own border, far off the x one.
  CHECK((ortho_escape_box(centre, pt(100, 10), r) == pt(30, 20)));
  CHECK((ortho_escape_box(centre, pt(-100, 30), r) == pt(10, 20)));
  // A corner is inside both spans: x wins the tie, then the nearer border.
  CHECK((ortho_escape_box(centre, pt(10, 10), r) == pt(10, 20)));
  CHECK((ortho_escape_box(centre, pt(30, 30), r) == pt(30, 20)));

  // A target two units past a long face, level with its middle, exits by that face.
  scav_rect const bar{ rect(0, 0, 4, 60) };
  CHECK((ortho_escape_box(pt(2, 30), pt(6, 30), bar) == pt(4, 30)));
  CHECK((ortho_escape_box(pt(2, 30), pt(-2, 30), bar) == pt(0, 30)));
}

TEST_CASE("ortho: a box with no width or no height still names a face") {
  // A zero-width box's two sides are one line; likewise a zero-height box's caps.
  scav_rect const upright{ rect(20, 0, 0, 60) };
  CHECK((ortho_escape_box(pt(20, 30), pt(20, -100), upright) == pt(20, 0)));
  CHECK((ortho_escape_box(pt(20, 30), pt(20, 200), upright) == pt(20, 60)));
  CHECK((ortho_escape_box(pt(20, 30), pt(100, 30), upright) == pt(20, 30)));

  scav_rect const flat{ rect(0, 20, 60, 0) };
  CHECK((ortho_escape_box(pt(30, 20), pt(-100, 20), flat) == pt(0, 20)));
  CHECK((ortho_escape_box(pt(30, 20), pt(200, 20), flat) == pt(60, 20)));
  CHECK((ortho_escape_box(pt(30, 20), pt(30, 100), flat) == pt(30, 20)));

  // A point box returns its own point on either axis.
  scav_rect const dot{ rect(10, 10, 0, 0) };
  CHECK((ortho_escape_box(pt(10, 10), pt(50, 10), dot) == pt(10, 10)));
  CHECK((ortho_escape_box(pt(10, 10), pt(10, 50), dot) == pt(10, 10)));
}

TEST_CASE("ortho: the box under a point is the innermost whose border holds it") {
  PodVector<scav_rect> const boxes{ rect(0, 0, 100, 100), rect(0, 20, 40, 40) };
  // On both boxes' left edges: the smaller wins.
  CHECK(ortho_box_at(pt(0, 30), boxes) == 1);
  // On the outer box only.
  CHECK(ortho_box_at(pt(0, 90), boxes) == 0);
  CHECK(ortho_box_at(pt(100, 50), boxes) == 0);
  CHECK(ortho_box_at(pt(50, 0), boxes) == 0);
  CHECK(ortho_box_at(pt(50, 100), boxes) == 0);
  // Corners count as on the border.
  CHECK(ortho_box_at(pt(40, 20), boxes) == 1);
  // A point on no box's border returns INVALID.
  CHECK(ortho_box_at(pt(50, 50), boxes) == INVALID);
  CHECK(ortho_box_at(pt(200, 200), boxes) == INVALID);
  CHECK(ortho_box_at(pt(0, 0), {}) == INVALID);

  // Equal areas: the first in list order wins.
  PodVector<scav_rect> const twins{ rect(0, 0, 10, 10), rect(0, 0, 10, 10) };
  CHECK(ortho_box_at(pt(0, 5), twins) == 0);
}

TEST_CASE("ortho: the ring point is one clearance straight out of the border") {
  scav_rect const r{ rect(10, 10, 20, 20) };
  CHECK((ortho_ring(pt(10, 20), r, 4) == pt(6, 20)));   // left
  CHECK((ortho_ring(pt(30, 20), r, 4) == pt(34, 20)));  // right
  CHECK((ortho_ring(pt(20, 10), r, 4) == pt(20, 6)));   // top
  CHECK((ortho_ring(pt(20, 30), r, 4) == pt(20, 34)));  // bottom

  // A corner is on two sides at once and resolves in the fixed order.
  CHECK((ortho_ring(pt(10, 10), r, 4) == pt(6, 10)));

  // Off the border, or zero clearance: `at` unchanged, meaning no ring.
  CHECK((ortho_ring(pt(20, 20), r, 4) == pt(20, 20)));
  CHECK((ortho_ring(pt(50, 50), r, 4) == pt(50, 50)));
  CHECK((ortho_ring(pt(10, 20), r, 0) == pt(10, 20)));
}

// --- The grid ---

TEST_CASE("ortho: an empty region is two lines each way and fully open") {
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 100, 80), {}, {}, 8, g));
  CHECK(g.xs == PodVector<int32_t>{ 0, 100 });
  CHECK(g.ys == PodVector<int32_t>{ 0, 80 });
  CHECK(g.nx() == 2);
  CHECK(g.ny() == 2);
  for (uint8_t const at : g.pass_h) { CHECK(at != 0); }
  for (uint8_t const at : g.pass_v) { CHECK(at != 0); }
}

TEST_CASE("ortho: the grid carries clearance lanes and never a box's own border") {
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), { rect(40, 40, 20, 20) }, {}, 5, g));
  CHECK(g.xs == PodVector<int32_t>{ 0, 35, 65, 100 });
  CHECK(g.ys == PodVector<int32_t>{ 0, 35, 65, 100 });

  // Zero clearance lays the lanes on the box borders.
  OrthoGrid tight;
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), { rect(40, 40, 20, 20) }, {}, 0, tight));
  CHECK(tight.xs == PodVector<int32_t>{ 0, 40, 60, 100 });
}

TEST_CASE("ortho: lines outside the region are dropped, so no route can leave") {
  OrthoGrid g;
  // The obstacle lies left of the region; its x lanes fall outside it.
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), { rect(-30, 40, 20, 20) }, {}, 5, g));
  for (int32_t const at : g.xs) {
    CHECK(at >= 0);
    CHECK(at <= 100);
  }
  // An anchor outside the region contributes no line either.
  OrthoGrid h;
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), {}, { pt(-5, 50), pt(50, 500) }, 5, h));
  CHECK(h.xs == PodVector<int32_t>{ 0, 100 });
  CHECK(h.ys == PodVector<int32_t>{ 0, 100 });
}

TEST_CASE("ortho: anchors inside the region each get their own pair of lines") {
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), {}, { pt(17, 3), pt(17, 90) }, 5, g));
  CHECK(g.xs == PodVector<int32_t>{ 0, 17, 100 });
  CHECK(g.ys == PodVector<int32_t>{ 0, 3, 90, 100 });
}

TEST_CASE("ortho: passability is closed exactly where a lane cuts a box") {
  OrthoGrid g;
  scav_rect const box{ rect(40, 40, 20, 20) };
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), { box }, { pt(50, 50) }, 0, g));

  // Every table entry agrees with `enters_box`.
  for (uint32_t iy = 0; iy < g.ny(); ++iy) {
    for (uint32_t ix = 0; (ix + 1) < g.nx(); ++ix) {
      bool const open{ g.pass_h[(iy * (g.nx() - 1)) + ix] != 0 };
      CHECK(open == !enters_box(pt(g.xs[ix], g.ys[iy]), pt(g.xs[ix + 1], g.ys[iy]), box));
    }
  }
  for (uint32_t iy = 0; (iy + 1) < g.ny(); ++iy) {
    for (uint32_t ix = 0; ix < g.nx(); ++ix) {
      bool const open{ g.pass_v[(iy * g.nx()) + ix] != 0 };
      CHECK(open == !enters_box(pt(g.xs[ix], g.ys[iy]), pt(g.xs[ix], g.ys[iy + 1]), box));
    }
  }
}

TEST_CASE("ortho: a grid past the vertex budget is refused rather than built") {
  // 400 small boxes on strides of 13 and 11 lay enough lines to pass the cap.
  PodVector<scav_rect> many;
  many.reserve(400);
  for (int32_t i = 0; i < 400; ++i) { many.push_back(rect(i * 13, i * 11, 5, 7)); }
  OrthoGrid g;
  CHECK(!ortho_grid(rect(0, 0, 8000, 8000), many, {}, 2, g));
  CHECK((Wide{ g.nx() } * g.ny()) > ORTHO_VERTEX_BUDGET);
  CHECK(g.pass_h.empty());
  CHECK(g.pass_v.empty());
}

// --- The search ---

TEST_CASE("ortho: a search to where it already is returns that one vertex") {
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), {}, {}, 5, g));
  OrthoScratch s;
  PodVector<uint32_t> path;
  REQUIRE(ortho_search(g, 0, 0, 100, s, path));
  CHECK(path == PodVector<uint32_t>{ 0 });
}

TEST_CASE("ortho: an out-of-range endpoint is refused, not clamped") {
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), {}, {}, 5, g));
  OrthoScratch s;
  PodVector<uint32_t> path{ 7 };
  CHECK(!ortho_search(g, 0, 999, 100, s, path));
  CHECK(path.empty());
  CHECK(!ortho_search(g, 999, 0, 100, s, path));
  CHECK(!ortho_search(g, 999, 999, 100, s, path));
}

TEST_CASE("ortho: an open grid gives the straight run and no turn") {
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), {}, {}, 5, g));
  REQUIRE(g.nx() == 2);
  OrthoScratch s;
  PodVector<uint32_t> path;

  // (0,0) to (100,0): one horizontal edge.
  REQUIRE(ortho_search(g, g.vertex(0, 0), g.vertex(1, 0), 500, s, path));
  CHECK(path == PodVector<uint32_t>{ g.vertex(0, 0), g.vertex(1, 0) });
  CHECK(path_cost(g, path, 500) == 100);

  // The diagonal corner costs both runs plus one bend.
  REQUIRE(ortho_search(g, g.vertex(0, 0), g.vertex(1, 1), 500, s, path));
  CHECK(path.size() == 3);
  CHECK(path_cost(g, path, 500) == 700);
  check_path_is_walkable(g, path);
}

TEST_CASE("ortho: a wall with no gap is unreachable rather than crossed") {
  OrthoGrid g;
  // The obstacle spans past the region's top and bottom.
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), { rect(40, -10, 20, 120) }, {}, 0, g));
  OrthoScratch s;
  PodVector<uint32_t> path;
  uint32_t const from{ g.vertex(0, ortho_index_of(g.ys, 50)) };
  uint32_t const to{ g.vertex(g.nx() - 1, ortho_index_of(g.ys, 50)) };
  // Every y line crosses the wall's interior: the two sides are disconnected.
  CHECK(!ortho_search(g, from, to, 500, s, path));
  CHECK(path.empty());
}

TEST_CASE("ortho: a box in the way is routed around, never through") {
  scav_rect const box{ rect(40, 40, 20, 20) };
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), { box }, { pt(0, 50), pt(100, 50) }, 0, g));
  OrthoScratch s;
  PodVector<uint32_t> path;
  uint32_t const from{ g.vertex(ortho_index_of(g.xs, 0), ortho_index_of(g.ys, 50)) };
  uint32_t const to{ g.vertex(ortho_index_of(g.xs, 100), ortho_index_of(g.ys, 50)) };
  REQUIRE(ortho_search(g, from, to, 100, s, path));
  check_path_is_walkable(g, path);
  for (uint32_t k = 0; (k + 1) < path.size(); ++k) {
    CHECK(!enters_box(g.point(path[k]), g.point(path[k + 1]), box));
  }
  CHECK(path.size() > 2);
}

TEST_CASE("ortho: the search returns an optimal path, checked against Dijkstra") {
  // Random grids small enough for the O(V^2) reference, each with 1 to 4 boxes.
  for (uint32_t seed = 0; seed < 60; ++seed) {
    CAPTURE(seed);
    uint32_t const r{ mix(seed) };
    PodVector<scav_rect> boxes;
    uint32_t const count{ 1 + (r % 4U) };
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t const q{ mix((seed * 31U) + i) };
      boxes.push_back(rect(static_cast<int32_t>(10 + (q % 60U)),
                           static_cast<int32_t>(10 + ((q >> 8U) % 60U)),
                           static_cast<int32_t>(5 + ((q >> 16U) % 25U)),
                           static_cast<int32_t>(5 + ((q >> 24U) % 25U))));
    }
    OrthoGrid g;
    REQUIRE(ortho_grid(rect(0, 0, 100, 100), boxes, {}, 3, g));

    for (Wide const bend : { Wide{ 0 }, Wide{ 7 }, Wide{ 500 } }) {
      CAPTURE(bend);
      uint32_t const vertices{ g.nx() * g.ny() };
      for (uint32_t trial = 0; trial < 6; ++trial) {
        uint32_t const from{ mix((seed * 7U) + trial) % vertices };
        uint32_t const to{ mix((seed * 13U) + trial + 1U) % vertices };
        CAPTURE(from);
        CAPTURE(to);
        // Both ends free, then one of the nine plane pairs.
        uint32_t const pair{ mix((seed * 23U) + trial) % 9U };
        for (std::pair<uint32_t, uint32_t> const planes :
             { std::pair{ INVALID, INVALID },
               std::pair{ plane_of(pair / 3), plane_of(pair % 3) } }) {
          auto const [from_plane, to_plane] = planes;
          CAPTURE(from_plane);
          CAPTURE(to_plane);
          PodVector<uint32_t> path;
          OrthoScratch s;
          bool const found{
            ortho_search(g, from, to, bend, s, path, from_plane, to_plane)
          };
          Wide const want{ reference_cost(g, from, to, bend, from_plane, to_plane) };
          CHECK(found == (want >= 0));
          if (!found) { continue; }
          check_path_is_walkable(g, path);
          CHECK(path.front() == from);
          CHECK(path.back() == to);
          CHECK(path_cost(g, path, bend, from_plane, to_plane) == want);
          for (uint32_t k = 0; (k + 1) < path.size(); ++k) {
            for (scav_rect const &box : boxes) {
              CHECK(!enters_box(g.point(path[k]), g.point(path[k + 1]), box));
            }
          }
        }
      }
    }
  }
}

TEST_CASE("ortho: the search returns the reference search's path node for node" *
          doctest::test_suite("full")) {
  // One scratch across grids of every size. Even pitches with a bend of 0 or of
  // one pitch tie often on `f` and `g`.
  OrthoScratch shared;
  ReferenceSearch reference;
  uint32_t compared{ 0 };
  auto const compare = [&](OrthoGrid const &g, uint32_t seed, Wide bend) {
    uint32_t const vertices{ g.nx() * g.ny() };
    for (uint32_t trial = 0; trial < 8; ++trial) {
      uint32_t const from{ mix((seed * 11U) + trial) % vertices };
      uint32_t const to{ mix((seed * 17U) + trial + 5U) % vertices };
      CAPTURE(from);
      CAPTURE(to);
      // Every third trial fixes one of the nine plane pairs.
      uint32_t const pair{ mix((seed * 29U) + trial) % 9U };
      uint32_t const from_plane{ ((trial % 3U) != 2U) ? INVALID : plane_of(pair / 3) };
      uint32_t const to_plane{ ((trial % 3U) != 2U) ? INVALID : plane_of(pair % 3) };
      CAPTURE(from_plane);
      CAPTURE(to_plane);
      PodVector<uint32_t> want;
      PodVector<uint32_t> got;
      OrthoScratch fresh;
      PodVector<uint32_t> alone;
      bool const a{
        reference
            .search(g, from, to, bend, ORTHO_EXPANSION_BUDGET, want, from_plane, to_plane)
      };
      bool const b{ ortho_search(g, from, to, bend, shared, got, from_plane, to_plane) };
      bool const c{ ortho_search(g, from, to, bend, fresh, alone, from_plane, to_plane) };
      CHECK(a == b);
      CHECK(a == c);
      CHECK(got == want);
      CHECK(alone == want);
      if (a) {
        CHECK(path_cost(g, got, bend, from_plane, to_plane) ==
              reference_cost(g, from, to, bend, from_plane, to_plane));
      }
      ++compared;
    }
  };
  for (uint32_t seed = 0; seed < 120; ++seed) {
    CAPTURE(seed);
    uint32_t const r{ mix(seed + 424242U) };
    uint32_t const nx{ 1 + (r % 13U) };
    uint32_t const ny{ 1 + ((r >> 8U) % 13U) };
    // Every fourth grid spans most of int32.
    int32_t pitch{ ((seed % 3U) == 2U) ? 0 : 10 };
    if ((seed % 4U) == 3U) { pitch = INT32_C(1) << 27U; }
    uint32_t const open{ 150 + ((r >> 16U) % 107U) };
    OrthoGrid const g{ lattice(seed, nx, ny, pitch, open) };
    CAPTURE(nx);
    CAPTURE(ny);
    CAPTURE(pitch);
    for (Wide const bend :
         { Wide{ 0 }, Wide{ 10 }, Wide{ 20 }, Wide{ 3 }, Wide{ 1000 } }) {
      CAPTURE(bend);
      compare(g, seed, bend);
    }
  }
  for (uint32_t seed = 0; seed < 40; ++seed) {
    CAPTURE(seed);
    PodVector<scav_rect> boxes;
    PodVector<scav_point> anchors;
    uint32_t const count{ 1 + (mix(seed + 77U) % 6U) };
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t const q{ mix((seed * 37U) + i + 9000U) };
      // Multiples of 10, as are the lanes at clearance 10.
      boxes.push_back(rect(static_cast<int32_t>(10 * (1 + (q % 14U))),
                           static_cast<int32_t>(10 * (1 + ((q >> 8U) % 14U))),
                           static_cast<int32_t>(10 * (1 + ((q >> 16U) % 3U))),
                           static_cast<int32_t>(10 * (1 + ((q >> 24U) % 3U)))));
      anchors.push_back(pt(static_cast<int32_t>(10 * ((q >> 4U) % 16U)),
                           static_cast<int32_t>(10 * ((q >> 12U) % 16U))));
    }
    OrthoGrid g;
    REQUIRE(ortho_grid(rect(0, 0, 160, 160), boxes, anchors, 10, g));
    for (Wide const bend : { Wide{ 0 }, Wide{ 10 }, Wide{ 500 } }) {
      CAPTURE(bend);
      compare(g, seed + 1000U, bend);
    }
  }
  CHECK(compared > 5000);
  CHECK(reference.tied_f > 10000);
  CHECK(reference.tied_fg > 1000);
}

TEST_CASE("ortho: the bend penalty is what decides between two equal detours") {
  // Free bends take the shortest line whatever it costs in turns; an expensive
  // bend prefers the route that turns less even where that is longer.
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 200, 200), { rect(50, 90, 100, 20) }, {}, 0, g));
  OrthoScratch s;
  PodVector<uint32_t> cheap;
  PodVector<uint32_t> dear;
  uint32_t const from{ g.vertex(ortho_index_of(g.xs, 0), ortho_index_of(g.ys, 100)) };
  uint32_t const to{ g.vertex(ortho_index_of(g.xs, 200), ortho_index_of(g.ys, 100)) };
  REQUIRE(ortho_search(g, from, to, 0, s, cheap));
  REQUIRE(ortho_search(g, from, to, 100000, s, dear));

  CHECK(path_cost(g, cheap, 0) <= path_cost(g, dear, 0));
  CHECK(path_cost(g, dear, 100000) <= path_cost(g, cheap, 100000));
}

TEST_CASE("ortho: a lead and a stub at right angles take the one path that bends once") {
  // Two equal L-paths join opposite corners. Leaving along the lead and arriving
  // along the stub turns once; the other path turns at each end as well.
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), {}, {}, 5, g));
  REQUIRE(g.nx() == 2);
  REQUIRE(g.ny() == 2);
  OrthoScratch s;
  PodVector<uint32_t> path;
  uint32_t const from{ g.vertex(0, 0) };
  uint32_t const to{ g.vertex(1, 1) };

  REQUIRE(ortho_search(g, from, to, 500, s, path, 0, 1));
  CHECK(path == PodVector<uint32_t>{ from, g.vertex(1, 0), to });
  CHECK(bends_of(g, path, 0, 1) == 1);
  CHECK(path_cost(g, path, 500, 0, 1) == 700);

  REQUIRE(ortho_search(g, from, to, 500, s, path, 1, 0));
  CHECK(path == PodVector<uint32_t>{ from, g.vertex(0, 1), to });
  CHECK(bends_of(g, path, 1, 0) == 1);
  CHECK(path_cost(g, path, 500, 1, 0) == 700);
}

TEST_CASE("ortho: of equal paths, the one turning at a fixed end is taken") {
  // A horizontal lead and stub a row apart: a jog in any column draws two bends
  // over one length, and the jog is at the lead's column or the stub's.
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 1000, 100), {}, { pt(10, 0) }, 5, g));
  REQUIRE(g.nx() == 3);
  REQUIRE(g.ny() == 2);
  OrthoScratch s;
  PodVector<uint32_t> path;
  REQUIRE(ortho_search(g, g.vertex(0, 0), g.vertex(2, 1), 500, s, path, 0, 0));
  CHECK(path_cost(g, path, 500, 0, 0) == 2100);
  uint32_t jog{ INVALID };
  for (uint32_t k = 0; (k + 1) < path.size(); ++k) {
    if ((path[k] % g.nx()) == (path[k + 1] % g.nx())) { jog = path[k] % g.nx(); }
  }
  CHECK(((jog == 0) || (jog == 2)));
}

TEST_CASE("ortho: a lead and a stub facing on one line take the straight run") {
  for (uint32_t const plane : { 0U, 1U }) {
    CAPTURE(plane);
    scav_point const a{ (plane == 0) ? pt(0, 50) : pt(50, 0) };
    scav_point const b{ (plane == 0) ? pt(200, 50) : pt(50, 200) };
    OrthoGrid g;
    REQUIRE(ortho_grid(rect(0, 0, 200, 200), {}, { a, b }, 5, g));
    OrthoScratch s;
    PodVector<uint32_t> path;
    uint32_t const from{ g.vertex(ortho_index_of(g.xs, a.x), ortho_index_of(g.ys, a.y)) };
    uint32_t const to{ g.vertex(ortho_index_of(g.xs, b.x), ortho_index_of(g.ys, b.y)) };
    REQUIRE(ortho_search(g, from, to, 500, s, path, plane, plane));
    CHECK(bends_of(g, path, plane, plane) == 0);
    CHECK(path_cost(g, path, 500, plane, plane) == 200);
  }
}

TEST_CASE(
    "ortho: a fixed start plane alone, or a fixed goal plane alone, picks the corner") {
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), {}, {}, 5, g));
  OrthoScratch s;
  PodVector<uint32_t> path;
  uint32_t const from{ g.vertex(0, 0) };
  uint32_t const to{ g.vertex(1, 1) };
  PodVector<uint32_t> const across{ from, g.vertex(1, 0), to };  // horizontal, then down
  PodVector<uint32_t> const down{ from, g.vertex(0, 1), to };    // vertical, then across

  // The start's plane is the first leg's; the goal takes the other.
  REQUIRE(ortho_search(g, from, to, 500, s, path, 0, INVALID));
  CHECK(path == across);
  REQUIRE(ortho_search(g, from, to, 500, s, path, 1, INVALID));
  CHECK(path == down);

  // The goal's plane is the last leg's; the start takes the other.
  REQUIRE(ortho_search(g, from, to, 500, s, path, INVALID, 1));
  CHECK(path == across);
  REQUIRE(ortho_search(g, from, to, 500, s, path, INVALID, 0));
  CHECK(path == down);
  CHECK(path_cost(g, path, 500, INVALID, 0) == 700);

  // A one-vertex path whose ends fix different planes costs one bend.
  REQUIRE(ortho_search(g, from, from, 500, s, path, 0, 1));
  CHECK(path == PodVector<uint32_t>{ from });
  CHECK(path_cost(g, path, 500, 0, 1) == 500);
}

TEST_CASE("ortho: an end with no fixed plane is searched as it was") {
  // A free corner takes the heap order's path, down then across, and a free end
  // costs the cheapest of the fixed pairs.
  OrthoGrid corner;
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), {}, {}, 5, corner));
  OrthoScratch s;
  PodVector<uint32_t> path;
  REQUIRE(ortho_search(corner, corner.vertex(0, 0), corner.vertex(1, 1), 500, s, path));
  CHECK(path == PodVector<uint32_t>{ corner.vertex(0, 0),
                                     corner.vertex(0, 1),
                                     corner.vertex(1, 1) });

  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 120, 120),
                     { rect(30, 30, 20, 40), rect(70, 20, 30, 30) },
                     {},
                     4,
                     g));
  uint32_t const vertices{ g.nx() * g.ny() };
  for (uint32_t trial = 0; trial < 40; ++trial) {
    CAPTURE(trial);
    uint32_t const from{ mix(trial + 31U) % vertices };
    uint32_t const to{ mix(trial + 7777U) % vertices };
    PodVector<uint32_t> implicit;
    PodVector<uint32_t> named;
    bool const a{ ortho_search(g, from, to, 300, s, implicit) };
    bool const b{ ortho_search(g, from, to, 300, s, named, INVALID, INVALID) };
    CHECK(a == b);
    CHECK(implicit == named);
    if (!a) { continue; }
    Wide cheapest{ -1 };
    for (uint32_t pair = 0; pair < 4; ++pair) {
      Wide const c{ reference_cost(g, from, to, 300, pair / 2, pair % 2) };
      if ((c >= 0) && ((cheapest < 0) || (c < cheapest))) { cheapest = c; }
    }
    CHECK(path_cost(g, implicit, 300) == cheapest);
  }
}

TEST_CASE("ortho: no passable edge comes within a clearance of any box") {
  // Anchors on the box's border lines lay grid lines along its edges.
  scav_rect const box{ rect(400, 400, 200, 200) };
  int32_t const clear{ 50 };
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 1000, 1000),
                     { box },
                     { pt(0, 400), pt(1000, 600), pt(400, 0) },
                     clear,
                     g));
  scav_rect const bumper{ .x = box.x - clear,
                          .y = box.y - clear,
                          .w = box.w + (2 * clear),
                          .h = box.h + (2 * clear) };
  for (uint32_t iy = 0; iy < g.ny(); ++iy) {
    for (uint32_t ix = 0; (ix + 1) < g.nx(); ++ix) {
      CAPTURE(ix);
      CAPTURE(iy);
      if (g.pass_h[(iy * (g.nx() - 1)) + ix] == 0) { continue; }
      CHECK(!enters_box(pt(g.xs[ix], g.ys[iy]), pt(g.xs[ix + 1], g.ys[iy]), bumper));
    }
  }
  for (uint32_t iy = 0; (iy + 1) < g.ny(); ++iy) {
    for (uint32_t ix = 0; ix < g.nx(); ++ix) {
      CAPTURE(ix);
      CAPTURE(iy);
      if (g.pass_v[(iy * g.nx()) + ix] == 0) { continue; }
      CHECK(!enters_box(pt(g.xs[ix], g.ys[iy]), pt(g.xs[ix], g.ys[iy + 1]), bumper));
    }
  }
}

TEST_CASE("ortho: zero clearance is a real mode, and it is the re-seat") {
  // A 200 gap between boxes grown by 150 is sealed; at zero clearance it is open.
  PodVector<scav_rect> const boxes{ rect(0, 400, 400, 200), rect(600, 400, 400, 200) };
  PodVector<scav_point> const anchors{ pt(500, 0), pt(500, 1000) };
  OrthoGrid sealed;
  OrthoGrid open;
  REQUIRE(ortho_grid(rect(0, 0, 1000, 1000), boxes, anchors, 150, sealed));
  REQUIRE(ortho_grid(rect(0, 0, 1000, 1000), boxes, anchors, 0, open));

  OrthoScratch s;
  PodVector<uint32_t> path;
  auto const ends = [](OrthoGrid const &g) {
    return std::pair<uint32_t, uint32_t>{
      g.vertex(ortho_index_of(g.xs, 500), ortho_index_of(g.ys, 0)),
      g.vertex(ortho_index_of(g.xs, 500), ortho_index_of(g.ys, 1000))
    };
  };
  auto const [sa, sb] = ends(sealed);
  auto const [oa, ob] = ends(open);
  CHECK(!ortho_search(sealed, sa, sb, 500, s, path));
  CHECK(ortho_search(open, oa, ob, 500, s, path));
}

TEST_CASE("ortho: a reused scratch answers exactly as a fresh one does") {
  // The generation stamp invalidates a reused scratch's entries between searches.
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 120, 120), { rect(40, 40, 30, 30) }, {}, 4, g));
  uint32_t const vertices{ g.nx() * g.ny() };

  OrthoScratch shared;
  for (uint32_t trial = 0; trial < 40; ++trial) {
    CAPTURE(trial);
    uint32_t const from{ mix(trial) % vertices };
    uint32_t const to{ mix(trial + 9999U) % vertices };
    PodVector<uint32_t> reused;
    PodVector<uint32_t> fresh;
    OrthoScratch alone;
    bool const a{ ortho_search(g, from, to, 300, shared, reused) };
    bool const b{ ortho_search(g, from, to, 300, alone, fresh) };
    CHECK(a == b);
    CHECK(reused == fresh);
  }
}

TEST_CASE("ortho: two identical searches return identical paths") {
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 150, 150),
                     { rect(30, 30, 20, 20), rect(80, 60, 25, 40) },
                     {},
                     6,
                     g));
  uint32_t const vertices{ g.nx() * g.ny() };
  for (uint32_t trial = 0; trial < 30; ++trial) {
    CAPTURE(trial);
    uint32_t const from{ mix(trial * 3U) % vertices };
    uint32_t const to{ mix((trial * 5U) + 1U) % vertices };
    OrthoScratch s1;
    OrthoScratch s2;
    PodVector<uint32_t> a;
    PodVector<uint32_t> b;
    CHECK(ortho_search(g, from, to, 200, s1, a) == ortho_search(g, from, to, 200, s2, b));
    CHECK(a == b);
  }
}

TEST_CASE("ortho: a search stops at the first entry popped above its limit") {
  // A start leaving across must turn up. An end turn costs a quarter less than the turn
  // the estimate counts, so the start's entry sits a quarter above the path's cost.
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 100, 100), {}, {}, 5, g));
  OrthoScratch s;
  std::array<Wide, 2> const seed{ 0, -1 };
  std::array<int32_t, 2> const heading{ 0, 0 };
  PodVector<uint32_t> hops;
  std::array<OrthoFinish, 2> out{};
  auto const run = [&](Wide limit) {
    hops.clear();
    return ortho_search_planes(g,
                               g.vertex(0, 0),
                               g.vertex(0, 1),
                               500,
                               s,
                               seed,
                               heading,
                               0,
                               INVALID,
                               0,
                               hops,
                               out,
                               nullptr,
                               false,
                               limit);
  };
  REQUIRE(run(INT64_MAX));
  Wide const cost{ out[1].cost };
  CHECK(cost == (4 * 100) + (4 * 500) - 1);
  PodVector<uint32_t> const want{ hops };

  REQUIRE(run(cost + 1));
  CHECK(out[1].cost == cost);
  CHECK(hops == want);
  CHECK_FALSE(run(cost));
  CHECK(out[1].cost < 0);
}

// --- The whole verb ---

namespace {

OrthogonalRouter const ORTHO;

// Fails when a segment of a routed, non-re-seated net runs along a box border.
void check_no_segment_hugs_a_box(RouteInput const &in, RouteOutput const &out) {
  for (uint32_t n = 0; n < in.nets.size(); ++n) {
    CAPTURE(n);
    if (out.metrics[n].failed != RouteFailure::None) { continue; }
    if (out.metrics[n].reseated != 0) { continue; }
    scav_span const at{ out.net_points[n] };
    for (uint32_t k = 0; (k + 1) < at.len; ++k) {
      scav_point const a{ out.points[at.off + k] };
      scav_point const b{ out.points[at.off + k + 1] };
      for (uint32_t i = 0; i < in.obstacles.size(); ++i) {
        scav_rect const &r{ in.obstacles[i] };
        CAPTURE(i);
        CAPTURE(k);
        if (a.y == b.y) {
          bool const on_cap{ (a.y == r.y) || (a.y == (r.y + r.h)) };
          bool const overlaps{ (imin(a.x, b.x) < (r.x + r.w)) && (imax(a.x, b.x) > r.x) };
          CHECK(!(on_cap && overlaps));
        } else {
          bool const on_side{ (a.x == r.x) || (a.x == (r.x + r.w)) };
          bool const overlaps{ (imin(a.y, b.y) < (r.y + r.h)) && (imax(a.y, b.y) > r.y) };
          CHECK(!(on_side && overlaps));
        }
      }
    }
  }
}

// Interior legs of routed, non-re-seated nets stay a clearance off every box; the
// first and last legs are exempt.
void check_keeps_its_clearance(RouteInput const &in, RouteOutput const &out) {
  int32_t const clear{ ortho_clearance(in.profile) };
  for (uint32_t n = 0; n < in.nets.size(); ++n) {
    CAPTURE(n);
    if (out.metrics[n].failed != RouteFailure::None) { continue; }
    if (out.metrics[n].reseated != 0) { continue; }
    scav_span const at{ out.net_points[n] };
    if (at.len < 3) { continue; }
    for (uint32_t k = 1; (k + 2) < at.len; ++k) {
      scav_point const a{ out.points[at.off + k] };
      scav_point const b{ out.points[at.off + k + 1] };
      for (uint32_t i = 0; i < in.obstacles.size(); ++i) {
        scav_rect const &r{ in.obstacles[i] };
        CAPTURE(i);
        CAPTURE(k);
        CHECK(!enters_box(
            a,
            b,
            rect(r.x - clear, r.y - clear, r.w + (2 * clear), r.h + (2 * clear))));
      }
    }
  }
}

// A routed net's end on a box border arrives perpendicular to it.
void check_ends_meet_boxes_square(RouteInput const &in, RouteOutput const &out) {
  for (uint32_t n = 0; n < in.nets.size(); ++n) {
    CAPTURE(n);
    if (out.metrics[n].failed != RouteFailure::None) { continue; }
    scav_span const at{ out.net_points[n] };
    if (at.len < 2) { continue; }
    for (uint32_t end = 0; end < 2; ++end) {
      CAPTURE(end);
      scav_point const tip{ (end == 0) ? out.points[at.off]
                                       : out.points[at.off + at.len - 1] };
      scav_point const next{ (end == 0) ? out.points[at.off + 1]
                                        : out.points[at.off + at.len - 2] };
      uint32_t const box{ ortho_box_at(tip, in.obstacles) };
      if (box == INVALID) { continue; }
      scav_rect const &r{ in.obstacles[box] };
      bool const on_side{ (tip.x == r.x) || (tip.x == (r.x + r.w)) };
      bool const on_cap{ (tip.y == r.y) || (tip.y == (r.y + r.h)) };
      bool const leg_horizontal{ tip.y == next.y };
      // A corner end is checked on neither axis.
      if (on_side && !on_cap) { CHECK(leg_horizontal); }
      if (on_cap && !on_side) { CHECK(!leg_horizontal); }
    }
  }
}

// Every segment of every routed net, against every obstacle it was given.
void check_no_net_enters_a_box(RouteInput const &in, RouteOutput const &out) {
  REQUIRE(out.net_points.size() == in.nets.size());
  REQUIRE(out.metrics.size() == in.nets.size());
  for (uint32_t n = 0; n < in.nets.size(); ++n) {
    CAPTURE(n);
    if (out.metrics[n].failed != RouteFailure::None) { continue; }
    scav_span const at{ out.net_points[n] };
    REQUIRE(at.len >= 1);
    for (uint32_t k = 0; (k + 1) < at.len; ++k) {
      scav_point const a{ out.points[at.off + k] };
      scav_point const b{ out.points[at.off + k + 1] };
      for (uint32_t i = 0; i < in.obstacles.size(); ++i) {
        CAPTURE(i);
        CHECK(!enters_box(a, b, in.obstacles[i]));
      }
    }
  }
}

}  // namespace

TEST_CASE("ortho: a router with nothing to do produces nothing") {
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 100, 100);
  RouteOutput out;
  out.points.push_back(pt(5, 5));  // cleared by the callee, per the contract
  ORTHO.route(in, out);
  CHECK(out.points.empty());
  CHECK(out.net_points.empty());
  CHECK(out.metrics.empty());
}

TEST_CASE("ortho: an unobstructed net is the straight line between its ends") {
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 1000, 1000);
  in.nets.push_back({ .src = pt(0, 500), .dst = pt(1000, 500) });
  RouteOutput out;
  ORTHO.route(in, out);

  REQUIRE(out.net_points.size() == 1);
  CHECK(out.metrics[0].failed == RouteFailure::None);
  CHECK(out.net_points[0].len == 2);
  CHECK((out.points[0] == pt(0, 500)));
  CHECK((out.points[1] == pt(1000, 500)));
}

TEST_CASE("ortho: a net whose ends name boxes starts and ends on their borders") {
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 1000, 400);
  in.obstacles.push_back(rect(100, 150, 100, 100));  // 0
  in.obstacles.push_back(rect(700, 150, 100, 100));  // 1
  in.nets.push_back(
      { .src = pt(150, 200), .dst = pt(750, 200), .src_obstacle = 0, .dst_obstacle = 1 });
  RouteOutput out;
  ORTHO.route(in, out);

  REQUIRE(out.net_points.size() == 1);
  CHECK(out.metrics[0].failed == RouteFailure::None);
  scav_span const at{ out.net_points[0] };
  // Each end moves from the given centre to its box's border.
  CHECK((out.points[at.off] == pt(200, 200)));
  CHECK((out.points[at.off + at.len - 1] == pt(700, 200)));
  check_no_net_enters_a_box(in, out);
}

TEST_CASE("ortho: a box between two ends is routed around it") {
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 1000, 1000);
  in.obstacles.push_back(rect(400, 300, 200, 400));
  in.nets.push_back({ .src = pt(0, 500), .dst = pt(1000, 500) });
  RouteOutput out;
  ORTHO.route(in, out);

  REQUIRE(out.net_points.size() == 1);
  CHECK(out.metrics[0].failed == RouteFailure::None);
  CHECK(route_bends(out, 0) >= 2);
  CHECK(out.net_points[0].len > 2);
  check_no_net_enters_a_box(in, out);
}

TEST_CASE("ortho: waypoints are threaded, in the order they were given") {
  // The end lies past the second waypoint, so no part of the route doubles back.
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 1000, 1000);
  in.waypoints.push_back(pt(300, 100));
  in.waypoints.push_back(pt(700, 900));
  in.nets.push_back(
      { .src = pt(0, 500), .dst = pt(1000, 900), .waypoint_off = 0, .waypoint_len = 2 });
  RouteOutput out;
  ORTHO.route(in, out);

  REQUIRE(out.net_points.size() == 1);
  CHECK(out.metrics[0].failed == RouteFailure::None);
  scav_span const at{ out.net_points[0] };
  // The route passes both waypoints, and the first one before the second.
  auto const on = [&](scav_point w) {
    for (uint32_t k = 0; (k + 1) < at.len; ++k) {
      scav_point const a{ out.points[at.off + k] };
      scav_point const b{ out.points[at.off + k + 1] };
      bool const between{ (imin(a.x, b.x) <= w.x) && (w.x <= imax(a.x, b.x)) &&
                          (imin(a.y, b.y) <= w.y) && (w.y <= imax(a.y, b.y)) };
      if (between && ((a.x == b.x) || (a.y == b.y))) { return k; }
    }
    return INVALID;
  };
  uint32_t const first{ on(pt(300, 100)) };
  uint32_t const second{ on(pt(700, 900)) };
  REQUIRE(first != INVALID);
  REQUIRE(second != INVALID);
  CHECK(first < second);
}

TEST_CASE("ortho: a route through a waypoint turns only where it must") {
  // Out of the right face, down through the waypoint at x=600, into the top face below:
  // one bend, where the run out meets the column.
  RouteInput in;
  in.profile = profile();
  in.region = rect(-200, -200, 1200, 1700);
  in.obstacles = { rect(0, 0, 400, 300), rect(300, 1000, 400, 300) };
  in.waypoints.push_back(pt(600, 500));
  in.nets.push_back({ .src = pt(200, 150),
                      .dst = pt(500, 1150),
                      .src_obstacle = 0,
                      .dst_obstacle = 1,
                      .waypoint_off = 0,
                      .waypoint_len = 1,
                      .src_face = 1,
                      .dst_face = 2 });
  RouteOutput out;
  ORTHO.route(in, out);
  REQUIRE(out.net_points.size() == 1);
  CHECK(out.metrics[0].failed == RouteFailure::None);
  CHECK(route_bends(out, 0) == 1);
}

namespace {

// Net 0 out of a tall box's left face to a bar far below-left; its aim clamps its seat to
// the face's bottom corner, where a box beside the face shuts the way left and down.
RouteInput clamped_departure() {
  RouteInput in;
  in.profile = profile();
  in.region = rect(-400, -400, 6600, 6800);
  in.obstacles = { rect(4000, 0, 2000, 3000),
                   rect(800, 1500, 1000, 4400),
                   rect(0, 5000, 64, 900) };
  in.nets.push_back({ .src = pt(5000, 1500),
                      .dst = pt(32, 5450),
                      .src_obstacle = 0,
                      .dst_obstacle = 2,
                      .src_face = 0,
                      .dst_face = 0 });
  return in;
}

// True when a segment of net `a`'s route crosses or touches one of net `b`'s.
bool routes_meet(RouteOutput const &out, uint32_t a, uint32_t b) {
  scav_span const p{ out.net_points[a] };
  scav_span const q{ out.net_points[b] };
  for (uint32_t i = 0; (i + 1) < p.len; ++i) {
    scav_point const a0{ out.points[p.off + i] };
    scav_point const a1{ out.points[p.off + i + 1] };
    for (uint32_t j = 0; (j + 1) < q.len; ++j) {
      scav_point const b0{ out.points[q.off + j] };
      scav_point const b1{ out.points[q.off + j + 1] };
      if ((std::max(std::min(a0.x, a1.x), std::min(b0.x, b1.x)) <=
           std::min(std::max(a0.x, a1.x), std::max(b0.x, b1.x))) &&
          (std::max(std::min(a0.y, a1.y), std::min(b0.y, b1.y)) <=
           std::min(std::max(a0.y, a1.y), std::max(b0.y, b1.y)))) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

TEST_CASE(
    "ortho: a departure clamped to a corner slides along its face to a clear way out") {
  RouteInput const in{ clamped_departure() };
  RouteOutput out;
  ORTHO.route(in, out);
  REQUIRE(out.net_points.size() == 1);
  CHECK(out.metrics[0].failed == RouteFailure::None);
  scav_point const seat{ out.points[out.net_points[0].off] };
  CHECK(seat.x == 4000);
  CHECK(seat.y < 1500);
  CHECK(route_bends(out, 0) == 2);
}

TEST_CASE("ortho: a sliding departure takes no seat whose route meets another route") {
  // A gap between two boxes beside the face is a short way out, but net 1 runs down it.
  RouteInput in{ clamped_departure() };
  in.obstacles[1] = rect(800, 1500, 1000, 400);
  in.obstacles.push_back(rect(800, 2800, 1000, 3100));
  in.nets.push_back({ .src = pt(1300, 1700),
                      .dst = pt(1300, 4350),
                      .src_obstacle = 1,
                      .dst_obstacle = 3,
                      .src_face = 3,
                      .dst_face = 2 });
  RouteOutput out;
  ORTHO.route(in, out);
  REQUIRE(out.net_points.size() == 2);
  CHECK(out.metrics[0].failed == RouteFailure::None);
  CHECK_FALSE(routes_meet(out, 0, 1));
  CHECK(route_bends(out, 0) == 2);
}

TEST_CASE("ortho: a sliding departure keeps a pitch from the other seats on its face") {
  // Net 1 arrives on the face just above the nearest clear way out; a small box far from
  // the face edges another a pitch beyond it.
  RouteInput in{ clamped_departure() };
  in.obstacles.push_back(rect(2500, 700, 100, 100));
  in.nets.push_back(
      { .src = pt(3000, 1300), .dst = pt(5000, 1500), .dst_obstacle = 0, .dst_face = 0 });
  RouteOutput out;
  ORTHO.route(in, out);
  REQUIRE(out.net_points.size() == 2);
  scav_point const seat{ out.points[out.net_points[0].off] };
  scav_point const other{ out.points[out.net_points[1].off + out.net_points[1].len - 1] };
  REQUIRE(other.x == 4000);
  CHECK(seat.x == 4000);
  CHECK(seat.y < 1500);
  CHECK(std::abs(seat.y - other.y) >= label_line_height(in.profile));
  CHECK_FALSE(routes_meet(out, 0, 1));
}

namespace {

// Routes `in` with each slide search run unbounded as well; the last slide's check.
OrthoSlideCheck slide_checked(RouteInput const &in, RouteOutput &out) {
  ortho_test_slide_verify(true);
  ORTHO.route(in, out);
  OrthoSlideCheck const c{ ortho_test_slide_last() };
  CHECK(ortho_test_slide_mismatches() == 0);
  ortho_test_slide_verify(false);
  return c;
}

}  // namespace

TEST_CASE(
    "ortho: a one-piece slide costs four quarters per unit drawn, less its two leads") {
  // The slid route's search cost is its drawn length and bends in quarters, less each
  // end's lead and the quarter its end turn saves; the limit allows a route drawn one less
  // than the old route's cost.
  RouteInput const in{ clamped_departure() };
  RouteOutput out;
  ortho_test_slide_verify(true);
  ORTHO.route(in, out);
  OrthoSlideCheck const c{ ortho_test_slide_last() };
  CHECK(ortho_test_slide_checked() == 1);
  CHECK(ortho_test_slide_mismatches() == 0);
  ortho_test_slide_verify(false);
  Wide const leads{ 2 * Wide{ ortho_clearance(in.profile) } };
  REQUIRE(c.pieces == 1);
  CHECK(c.drawn < c.before);
  CHECK(c.cost == ((4 * (c.drawn - leads)) - 1));
  CHECK(c.limit == ((4 * (c.before - 1 - leads)) + 1));
}

TEST_CASE("ortho: a slid route folding back off its end's ring is bounded with that run") {
  // The ring is 300 out and a box shuts the column down to it, so the route runs down the
  // clearance line and back out to the ring; the drawing folds that run away.
  RouteInput in{ clamped_departure() };
  in.nets[0].dst_clear = 300;
  in.obstacles.push_back(rect(-380, 3000, 100, 500));
  RouteOutput out;
  OrthoSlideCheck const c{ slide_checked(in, out) };
  scav_span const at{ out.net_points[0] };
  REQUIRE(at.len >= 2);
  CHECK((out.points[at.off + at.len - 2] == pt(-152, 5096)));
  CHECK((out.points[at.off + at.len - 1] == pt(0, 5096)));
  Wide const leads{ Wide{ ortho_clearance(in.profile) } + 300 };
  Wide const run{ 300 - ortho_clearance(in.profile) };  // ring to the bar's clearance line
  REQUIRE(c.pieces == 1);
  CHECK(c.drawn < c.before);
  CHECK(c.cost > (4 * (c.drawn - leads)));
  CHECK(c.cost <= ((4 * (c.drawn - leads)) + (8 * run)));
  CHECK(c.limit == ((4 * (c.before - 1 - leads)) + (8 * run) + 1));
}

TEST_CASE("ortho: a slid route leaving its ring back toward its box is not bounded") {
  // The ring is 600 out and a box shuts every way left past the ring's line, so the route
  // steps back to the clearance line to climb; the drawing folds that step away.
  RouteInput in;
  in.profile = profile();
  in.region = rect(-400, -400, 6600, 6800);
  in.obstacles = { rect(4000, 0, 2000, 3000),
                   rect(-400, 200, 3700, 800),
                   rect(0, -350, 64, 200),
                   rect(6100, 2100, 10, 10) };
  in.occupied.push_back({ .obstacle = 0, .face = 0, .lo = 0, .len = 1128 });
  in.nets.push_back({ .src = pt(5000, 1500),
                      .dst = pt(32, -250),
                      .src_obstacle = 0,
                      .dst_obstacle = 2,
                      .src_face = 0,
                      .dst_face = 1,
                      .src_clear = 600 });
  RouteOutput out;
  OrthoSlideCheck const c{ slide_checked(in, out) };
  scav_span const at{ out.net_points[0] };
  REQUIRE(at.len >= 2);
  CHECK((out.points[at.off] == pt(4000, 1128)));
  CHECK((out.points[at.off + 1] == pt(3428, 1128)));
  Wide const leads{ 600 + Wide{ ortho_clearance(in.profile) } };
  REQUIRE(c.pieces == 1);
  CHECK(c.limit == INT64_MAX);
  CHECK(c.cost > (4 * (c.drawn - leads)));
}

TEST_CASE("ortho: a slid route through a waypoint is not bounded") {
  // The waypoint ends a one-line pocket, so the route runs in and back out; the drawing
  // folds the pocket away and the slid route wins at a search cost past four times the
  // cost it beats.
  RouteInput in{ clamped_departure() };
  in.obstacles.push_back(rect(1700, -400, 172, 500));
  in.obstacles.push_back(rect(2128, -400, 100, 500));
  in.waypoints.push_back(pt(2000, -200));
  in.nets[0].waypoint_len = 1;
  RouteOutput out;
  OrthoSlideCheck const c{ slide_checked(in, out) };
  scav_span const at{ out.net_points[0] };
  for (uint32_t k = 0; k < at.len; ++k) { CHECK(out.points[at.off + k].y != -200); }
  REQUIRE(c.pieces == 2);
  CHECK(c.limit == INT64_MAX);
  CHECK(c.drawn < c.before);
  CHECK(c.cost > ((4 * (c.before - 1)) + 1));
}

namespace {

// Boxes at x 100 and 400, 100 square, on a 600 by 300 region, clearance 10.
OrthoGrid slide_grid(PodVector<scav_point> const &anchors) {
  OrthoGrid g;
  REQUIRE(ortho_grid(rect(0, 0, 600, 300),
                     { rect(100, 100, 100, 100), rect(400, 100, 100, 100) },
                     anchors,
                     10,
                     g));
  return g;
}

uint32_t vertex_at(OrthoGrid const &g, scav_point at) {
  return g.vertex(ortho_index_of(g.xs, at.x), ortho_index_of(g.ys, at.y));
}

}  // namespace

TEST_CASE(
    "ortho: a slide's limit is four quarters per unit it must beat, less its leads") {
  // From the left box's ring to the right box's ring: both leads 10, both blocked inward.
  OrthoGrid const g{ slide_grid({ pt(90, 120), pt(90, 150), pt(90, 180), pt(390, 150) }) };
  PodVector<uint32_t> const starts{ vertex_at(g, pt(90, 120)),
                                    vertex_at(g, pt(90, 150)),
                                    vertex_at(g, pt(90, 180)) };
  scav_point const seat{ pt(400, 150) };
  CHECK(ortho_slide_limit(g,
                          starts,
                          pt(100, 150),
                          pt(90, 150),
                          vertex_at(g, pt(390, 150)),
                          &seat,
                          1,
                          1000) == ((4 * (1000 - 1 - 10 - 10)) + 1));
  // No tail: the end is the search's goal.
  CHECK(ortho_slide_limit(g,
                          starts,
                          pt(100, 150),
                          pt(90, 150),
                          vertex_at(g, pt(390, 150)),
                          &seat,
                          0,
                          1000) == ((4 * (1000 - 1 - 10)) + 1));
}

TEST_CASE("ortho: a slide whose ring point opens toward its box has no limit") {
  // Ring points 20 out: the step back to the clearance line is open.
  OrthoGrid const g{ slide_grid({ pt(80, 120), pt(80, 150), pt(80, 180), pt(390, 150) }) };
  PodVector<uint32_t> starts{ vertex_at(g, pt(80, 150)) };
  scav_point const seat{ pt(400, 150) };
  uint32_t const to{ vertex_at(g, pt(390, 150)) };
  CHECK(ortho_slide_limit(g, starts, pt(100, 150), pt(80, 150), to, &seat, 1, 1000) ==
        INT64_MAX);
}

TEST_CASE(
    "ortho: a slide whose tail turns back on itself or repeats a point has no limit") {
  OrthoGrid const g{ slide_grid({ pt(90, 150), pt(90, 180), pt(370, 150) }) };
  PodVector<uint32_t> const starts{ vertex_at(g, pt(90, 150)), vertex_at(g, pt(90, 180)) };
  uint32_t const to{ vertex_at(g, pt(370, 150)) };
  // Held outward from the end: the point nearest `to` last.
  std::array<scav_point, 2> const onward{ pt(420, 150), pt(400, 150) };
  std::array<scav_point, 2> const back{ pt(380, 150), pt(400, 150) };
  std::array<scav_point, 2> const repeat{ pt(400, 150), pt(400, 150) };
  CHECK(ortho_slide_limit(g,
                          starts,
                          pt(100, 150),
                          pt(90, 150),
                          to,
                          onward.data(),
                          2,
                          1000) == ((4 * (1000 - 1 - 10 - 50)) + (8 * 20) + 1));
  CHECK(
      ortho_slide_limit(g, starts, pt(100, 150), pt(90, 150), to, back.data(), 2, 1000) ==
      INT64_MAX);
  CHECK(ortho_slide_limit(g,
                          starts,
                          pt(100, 150),
                          pt(90, 150),
                          to,
                          repeat.data(),
                          2,
                          1000) == INT64_MAX);
}

TEST_CASE(
    "ortho: a slide's limit adds the run a route may make up to its end from beyond") {
  OrthoGrid const g{ slide_grid(
      { pt(90, 150), pt(90, 180), pt(370, 150), pt(300, 150) }) };
  PodVector<uint32_t> const starts{ vertex_at(g, pt(90, 150)), vertex_at(g, pt(90, 180)) };
  scav_point const seat{ pt(400, 150) };
  // Ring 30 out: 20 of it open from the ring to the clearance line.
  CHECK(ortho_slide_limit(g,
                          starts,
                          pt(100, 150),
                          pt(90, 150),
                          vertex_at(g, pt(370, 150)),
                          &seat,
                          1,
                          1000) == ((4 * (1000 - 1 - 10 - 30)) + (8 * 20) + 1));
  // A stub whose whole leg is open has no limit.
  scav_point const stub{ pt(370, 150) };
  CHECK(ortho_slide_limit(g,
                          starts,
                          pt(100, 150),
                          pt(90, 150),
                          vertex_at(g, pt(300, 150)),
                          &stub,
                          1,
                          1000) == INT64_MAX);
  // Nor has an end on a ring point, its tail back along the lead.
  scav_point const face{ pt(100, 180) };
  CHECK(ortho_slide_limit(g,
                          starts,
                          pt(100, 150),
                          pt(90, 150),
                          vertex_at(g, pt(90, 180)),
                          &face,
                          1,
                          1000) == INT64_MAX);
}

TEST_CASE("ortho: an attached seat lies on the face its aim escapes by") {
  scav_rect const r{ rect(100, 100, 400, 200) };
  for (int32_t x = -200; x <= 800; x += 50) {
    for (int32_t y = -200; y <= 600; y += 50) {
      CAPTURE(x);
      CAPTURE(y);
      scav_point const seat{ ortho_attach_box(pt(x, y), r, 96, false, 24) };
      CHECK(face_of(seat, r) == ortho_escape_face(pt(x, y), r));
    }
  }
}

TEST_CASE("ortho: a route reaches a waypoint rather than doubling back from it") {
  // Doubling back counts as two turns, so the route runs up to the waypoint and round.
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 1000, 1000);
  in.waypoints.push_back(pt(0, 100));
  in.nets.push_back(
      { .src = pt(0, 500), .dst = pt(600, 500), .waypoint_off = 0, .waypoint_len = 1 });
  RouteOutput out;
  ORTHO.route(in, out);

  REQUIRE(out.net_points.size() == 1);
  CHECK(out.metrics[0].failed == RouteFailure::None);
  scav_span const at{ out.net_points[0] };
  bool reached{ false };
  for (uint32_t k = 0; k < at.len; ++k) {
    reached = reached || (out.points[at.off + k] == pt(0, 100));
  }
  CHECK(reached);
  CHECK(route_bends(out, 0) == 2);
  // A path through the waypoint turns once.
  CHECK(cost_path_turns(rect(0, 500, 0, 0), 4, { pt(0, 100) }, rect(600, 500, 0, 0), 4) ==
        1);
}

TEST_CASE("ortho: a stubbed end leaves along its stub before it turns") {
  // Level ends run straight across; a stub straight up from the source sends the route up
  // to it first, with or without a corridor.
  for (bool const corridor : { false, true }) {
    CAPTURE(corridor);
    RouteInput in;
    in.profile = profile();
    in.region = rect(0, 0, 1000, 1000);
    if (corridor) { in.waypoints.push_back(pt(300, 900)); }
    RouteNet net{ .src = pt(500, 900), .dst = pt(100, 900) };
    net.waypoint_len = corridor ? 1U : 0U;
    RouteOutput plain;
    in.nets.push_back(net);
    ORTHO.route(in, plain);
    REQUIRE(plain.net_points.size() == 1);
    CHECK((plain.points[plain.net_points[0].off + 1].y != 700));

    net.src_stubbed = 1;
    net.src_stub = pt(500, 700);
    in.nets[0] = net;
    RouteOutput out;
    ORTHO.route(in, out);
    REQUIRE(out.net_points.size() == 1);
    CHECK(out.metrics[0].failed == RouteFailure::None);
    scav_span const at{ out.net_points[0] };
    REQUIRE(at.len >= 3);
    CHECK((out.points[at.off] == pt(500, 900)));
    CHECK(out.points[at.off + 1].x == 500);
    CHECK(out.points[at.off + 1].y <= 700);
    CHECK((out.points[at.off + at.len - 1] == pt(100, 900)));
  }
}

TEST_CASE("ortho: a net whose stub reaches its other end is that one leg") {
  // The destination is a point on a box's face; the leg straight to it is the whole net.
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 1000, 1000);
  in.obstacles.push_back(rect(400, 200, 200, 400));
  RouteNet net{ .src = pt(500, 900), .dst = pt(500, 600) };
  net.src_stubbed = 1;
  net.src_stub = pt(500, 600);
  in.nets.push_back(net);
  RouteOutput out;
  ORTHO.route(in, out);
  REQUIRE(out.net_points.size() == 1);
  CHECK(out.metrics[0].failed == RouteFailure::None);
  CHECK(out.metrics[0].reseated == 0);
  scav_span const at{ out.net_points[0] };
  REQUIRE(at.len == 2);
  CHECK((out.points[at.off] == pt(500, 900)));
  CHECK((out.points[at.off + 1] == pt(500, 600)));
}

TEST_CASE("ortho: a gap is a wall routes go round, and a stub crosses it") {
  // The gap runs down the middle from the top; a net across it goes round its end, and a
  // net from inside it leaves along its stub.
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 1000, 1000);
  in.gaps.push_back(rect(450, 0, 100, 800));
  in.nets.push_back({ .src = pt(100, 400), .dst = pt(900, 400) });
  RouteNet from_gap{ .src = pt(500, 400), .dst = pt(100, 200) };
  from_gap.src_stubbed = 1;
  from_gap.src_stub = pt(450, 400);
  in.nets.push_back(from_gap);
  RouteOutput out;
  ORTHO.route(in, out);
  REQUIRE(out.net_points.size() == 2);
  for (uint32_t n = 0; n < 2; ++n) {
    CAPTURE(n);
    CHECK(out.metrics[n].failed == RouteFailure::None);
    scav_span const at{ out.net_points[n] };
    for (uint32_t k = (n == 0) ? 0U : 1U; (k + 1) < at.len; ++k) {
      CHECK_FALSE(
          enters_box(out.points[at.off + k], out.points[at.off + k + 1], in.gaps[0]));
    }
  }
  CHECK(route_bends(out, 0) >= 2);
  scav_span const stubbed{ out.net_points[1] };
  CHECK((out.points[stubbed.off] == pt(500, 400)));
  CHECK((out.points[stubbed.off + 1].y == 400));
  CHECK(out.points[stubbed.off + 1].x <= 450);
}

TEST_CASE("ortho: a port's arrival level with its waypoint keeps its seat") {
  // The arrival's leg runs from its waypoint, level with box 0's left face; a
  // departure to box 1 shares the seat.
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 3000, 2000);
  in.obstacles = { rect(1000, 500, 400, 400), rect(100, 500, 200, 400) };
  in.waypoints = { pt(500, 700) };
  in.nets = {
    { .src = pt(600, 1500),
      .dst = pt(1200, 700),
      .dst_obstacle = 0,
      .waypoint_off = 0,
      .waypoint_len = 1 },
    { .src = pt(1200, 700), .dst = pt(200, 700), .src_obstacle = 0, .dst_obstacle = 1 },
  };
  RouteOutput out;
  ORTHO.route(in, out);
  REQUIRE(out.metrics[0].failed == RouteFailure::None);
  REQUIRE(out.metrics[1].failed == RouteFailure::None);
  scav_span const arrival{ out.net_points[0] };
  scav_span const departure{ out.net_points[1] };
  CHECK((out.points[arrival.off + arrival.len - 1] == pt(1000, 700)));
  CHECK(out.points[arrival.off + arrival.len - 2].y == 700);  // one straight leg
  CHECK(out.points[departure.off].y != 700);
}

TEST_CASE("ortho: an anchor outside the region degrades that net and only it") {
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 100, 100);
  in.nets.push_back({ .src = pt(0, 50), .dst = pt(100, 50) });
  in.nets.push_back({ .src = pt(0, 50), .dst = pt(5000, 50) });
  RouteOutput out;
  ORTHO.route(in, out);

  REQUIRE(out.net_points.size() == 2);
  CHECK(out.metrics[0].failed == RouteFailure::None);
  CHECK(out.metrics[1].failed == RouteFailure::OutsideRegion);
  // The fallback is the straight line between the net's ends.
  scav_span const at{ out.net_points[1] };
  CHECK(at.len == 2);
  CHECK((out.points[at.off] == pt(0, 50)));
  CHECK((out.points[at.off + 1] == pt(5000, 50)));
}

TEST_CASE("ortho: a grid past the budget degrades every net in the frame") {
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 6000, 6000);
  // 300 small boxes on strides of 13 and 11 lay enough lines to pass the cap.
  for (int32_t i = 0; i < 300; ++i) { in.obstacles.push_back(rect(i * 13, i * 11, 5, 7)); }
  in.nets.push_back({ .src = pt(0, 3000), .dst = pt(6000, 3000) });
  RouteOutput out;
  ORTHO.route(in, out);

  REQUIRE(out.metrics.size() == 1);
  CHECK(out.metrics[0].failed == RouteFailure::TooLarge);
  CHECK(out.net_points[0].len == 2);
}

TEST_CASE("ortho: a polyline never carries the same point twice in a row") {
  // Both ends at box 0's centre.
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 2000, 2000);
  in.obstacles.push_back(rect(500, 500, 400, 400));
  in.nets.push_back(
      { .src = pt(700, 700), .dst = pt(700, 700), .src_obstacle = 0, .dst_obstacle = 0 });
  RouteOutput out;
  ORTHO.route(in, out);

  REQUIRE(out.net_points.size() == 1);
  scav_span const at{ out.net_points[0] };
  REQUIRE(at.len >= 1);
  for (uint32_t k = 0; (k + 1) < at.len; ++k) {
    CAPTURE(k);
    bool const same{ (out.points[at.off + k].x == out.points[at.off + k + 1].x) &&
                     (out.points[at.off + k].y == out.points[at.off + k + 1].y) };
    CHECK(!same);
  }
}

TEST_CASE("ortho: the same frame routed twice comes out identical") {
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 800, 800);
  in.obstacles.push_back(rect(100, 100, 200, 150));
  in.obstacles.push_back(rect(450, 300, 180, 220));
  for (uint32_t i = 0; i < 12; ++i) {
    uint32_t const q{ mix(i) };
    in.nets.push_back({ .src = pt(0, static_cast<int32_t>(q % 800U)),
                        .dst = pt(800, static_cast<int32_t>((q >> 12U) % 800U)) });
  }
  RouteOutput a;
  RouteOutput b;
  ORTHO.route(in, a);
  ORTHO.route(in, b);

  REQUIRE(a.points.size() == b.points.size());
  for (uint32_t i = 0; i < a.points.size(); ++i) { CHECK(a.points[i] == b.points[i]); }
  for (uint32_t i = 0; i < a.metrics.size(); ++i) {
    CHECK(a.metrics[i].failed == b.metrics[i].failed);
  }
}

TEST_CASE("ortho: a larger frame routed in between leaves no trace in the next answer") {
  // The frame between the two routes of `small` is larger on every axis, and its
  // enclosure's band crosses all of `small`'s region.
  RouteInput small;
  small.profile = profile();
  small.region = rect(0, 0, 800, 600);
  small.enclosure = rect(20, 20, 760, 560);
  small.obstacles = { rect(100, 100, 150, 100), rect(500, 350, 160, 120) };
  small.inscribed = { 0, 1 };
  small.corner = { 12, 0 };
  small.waypoints = { pt(400, 300) };
  small.nets.push_back(
      { .src = pt(175, 150), .dst = pt(580, 410), .src_obstacle = 0, .dst_obstacle = 1 });
  small.nets.push_back({ .src = pt(20, 500),
                         .dst = pt(175, 150),
                         .dst_obstacle = 0,
                         .waypoint_off = 0,
                         .waypoint_len = 1 });

  RouteInput large;
  large.profile = small.profile;
  large.region = rect(-200, -200, 2400, 2400);
  large.enclosure = rect(1000, 1000, 900, 900);
  for (uint32_t i = 0; i < 9; ++i) {
    uint32_t const q{ mix(i + 40U) };
    large.obstacles.push_back(rect(static_cast<int32_t>(1050 + ((i % 3U) * 280U)),
                                   static_cast<int32_t>(1050 + ((i / 3U) * 280U)),
                                   static_cast<int32_t>(80 + (q % 60U)),
                                   static_cast<int32_t>(80 + ((q >> 8U) % 60U))));
    large.inscribed.push_back(static_cast<uint8_t>(i % 2U));
    large.corner.push_back(static_cast<int32_t>((q >> 16U) % 20U));
    large.waypoints.push_back(pt(static_cast<int32_t>(1030 + (i * 90U)), 1900 - 40));
  }
  for (uint32_t i = 0; i < 16; ++i) {
    uint32_t const q{ mix(i + 90U) };
    uint32_t const from{ q % 9U };
    uint32_t const to{ (q >> 8U) % 9U };
    scav_rect const &a{ large.obstacles[from] };
    scav_rect const &b{ large.obstacles[to] };
    large.nets.push_back({ .src = pt(a.x + (a.w / 2), a.y + (a.h / 2)),
                           .dst = pt(b.x + (b.w / 2), b.y + (b.h / 2)),
                           .src_obstacle = from,
                           .dst_obstacle = to,
                           .waypoint_off = i % 9U,
                           .waypoint_len = ((i % 4U) == 0) ? 1U : 0U });
  }

  RouteOutput first;
  RouteOutput between;
  RouteOutput again;
  ORTHO.route(small, first);
  ORTHO.route(large, between);
  ORTHO.route(small, again);

  REQUIRE(between.net_points.size() == large.nets.size());
  REQUIRE(first.points.size() == again.points.size());
  for (uint32_t i = 0; i < first.points.size(); ++i) {
    CAPTURE(i);
    CHECK(first.points[i] == again.points[i]);
  }
  REQUIRE(first.net_points.size() == small.nets.size());
  REQUIRE(again.net_points.size() == small.nets.size());
  for (uint32_t n = 0; n < small.nets.size(); ++n) {
    CAPTURE(n);
    CHECK(first.net_points[n].off == again.net_points[n].off);
    CHECK(first.net_points[n].len == again.net_points[n].len);
    CHECK(first.metrics[n].failed == again.metrics[n].failed);
    CHECK(first.metrics[n].reseated == again.metrics[n].reseated);
    CHECK(first.metrics[n].failed == RouteFailure::None);
  }
}

TEST_CASE("ortho: no generated frame routes a segment through a box") {
  // Generated frames: rows of boxes with lanes between, nets between random box pairs.
  scav_profile const p{ profile() };
  for (uint32_t seed = 0; seed < 50; ++seed) {
    CAPTURE(seed);
    uint32_t const r{ mix(seed) };
    RouteInput in;
    in.profile = p;
    in.region = rect(0, 0, 2000, 2000);

    uint32_t const rows{ 2 + (r % 3U) };
    uint32_t const cols{ 2 + ((r >> 4U) % 3U) };
    for (uint32_t row = 0; row < rows; ++row) {
      for (uint32_t col = 0; col < cols; ++col) {
        uint32_t const q{ mix((seed * 101U) + (row * 7U) + col) };
        in.obstacles.push_back(rect(static_cast<int32_t>(150 + (col * 500U)),
                                    static_cast<int32_t>(150 + (row * 500U)),
                                    static_cast<int32_t>(120 + (q % 200U)),
                                    static_cast<int32_t>(120 + ((q >> 8U) % 200U))));
      }
    }
    for (uint32_t net = 0; net < 8; ++net) {
      uint32_t const q{ mix((seed * 977U) + net) };
      auto const boxes{ static_cast<uint32_t>(in.obstacles.size()) };
      uint32_t const from{ q % boxes };
      uint32_t const to{ (q >> 8U) % boxes };
      scav_rect const &a{ in.obstacles[from] };
      scav_rect const &b{ in.obstacles[to] };
      in.nets.push_back({ .src = pt(a.x + (a.w / 2), a.y + (a.h / 2)),
                          .dst = pt(b.x + (b.w / 2), b.y + (b.h / 2)),
                          .src_obstacle = from,
                          .dst_obstacle = to });
    }

    RouteOutput out;
    ORTHO.route(in, out);
    check_no_net_enters_a_box(in, out);
    check_no_segment_hugs_a_box(in, out);
    check_ends_meet_boxes_square(in, out);
    check_keeps_its_clearance(in, out);
    // Every net between two distinct boxes routes without failure.
    for (uint32_t n = 0; n < in.nets.size(); ++n) {
      CAPTURE(n);
      if (in.nets[n].src_obstacle == in.nets[n].dst_obstacle) { continue; }
      CHECK(out.metrics[n].failed == RouteFailure::None);
    }
  }
}

TEST_CASE("ortho: every route stays inside the region it was given") {
  scav_profile const p{ profile() };
  for (uint32_t seed = 0; seed < 25; ++seed) {
    CAPTURE(seed);
    RouteInput in;
    in.profile = p;
    in.region = rect(-500, -500, 1500, 1200);
    in.obstacles.push_back(rect(-100, -100, 300, 300));
    in.obstacles.push_back(rect(400, 200, 250, 350));
    for (uint32_t net = 0; net < 6; ++net) {
      uint32_t const q{ mix((seed * 61U) + net) };
      in.nets.push_back(
          { .src = pt(-500, static_cast<int32_t>(q % 1200U) - 500),
            .dst = pt(1000, static_cast<int32_t>((q >> 11U) % 1200U) - 500) });
    }
    RouteOutput out;
    ORTHO.route(in, out);
    for (uint32_t n = 0; n < in.nets.size(); ++n) {
      CAPTURE(n);
      if (out.metrics[n].failed != RouteFailure::None) { continue; }
      scav_span const at{ out.net_points[n] };
      for (uint32_t k = 0; k < at.len; ++k) {
        scav_point const q{ out.points[at.off + k] };
        CHECK(q.x >= in.region.x);
        CHECK(q.x <= (in.region.x + in.region.w));
        CHECK(q.y >= in.region.y);
        CHECK(q.y <= (in.region.y + in.region.h));
      }
    }
    check_no_net_enters_a_box(in, out);
    check_no_segment_hugs_a_box(in, out);
  }
}

TEST_CASE("ortho: an end on a box leaves it square, one clearance out") {
  scav_profile const p{ profile() };
  int32_t const clear{ ortho_clearance(p) };
  RouteInput in;
  in.profile = p;
  in.region = rect(0, 0, 4000, 2000);
  in.obstacles.push_back(rect(500, 800, 400, 400));   // 0
  in.obstacles.push_back(rect(2500, 800, 400, 400));  // 1
  in.nets.push_back({ .src = pt(700, 1000),
                      .dst = pt(2700, 1000),
                      .src_obstacle = 0,
                      .dst_obstacle = 1 });
  RouteOutput out;
  ORTHO.route(in, out);

  REQUIRE(out.metrics[0].failed == RouteFailure::None);
  scav_span const at{ out.net_points[0] };
  REQUIRE(at.len >= 2);
  // The polyline ends on the two facing borders.
  CHECK((out.points[at.off] == pt(900, 1000)));
  CHECK((out.points[at.off + at.len - 1] == pt(2500, 1000)));
  // The first leg runs perpendicular to the border, at least one clearance long.
  CHECK(out.points[at.off + 1].y == 1000);
  CHECK(out.points[at.off + 1].x >= (900 + clear));
  check_ends_meet_boxes_square(in, out);
  check_no_segment_hugs_a_box(in, out);
}

TEST_CASE("ortho: a route squeezed past a box does not run along its edge") {
  // Each net's ends lie on the line of one of the box's borders.
  scav_profile const p{ profile() };
  RouteInput in;
  in.profile = p;
  in.region = rect(0, 0, 4000, 3000);
  in.obstacles.push_back(rect(1000, 1000, 2000, 1000));
  in.nets.push_back({ .src = pt(0, 1000), .dst = pt(4000, 1000) });
  in.nets.push_back({ .src = pt(0, 2000), .dst = pt(4000, 2000) });
  in.nets.push_back({ .src = pt(1000, 0), .dst = pt(1000, 3000) });
  RouteOutput out;
  ORTHO.route(in, out);

  for (uint32_t n = 0; n < in.nets.size(); ++n) {
    CAPTURE(n);
    CHECK(out.metrics[n].failed == RouteFailure::None);
  }
  check_no_net_enters_a_box(in, out);
  check_no_segment_hugs_a_box(in, out);
  check_keeps_its_clearance(in, out);
}

TEST_CASE("ortho: the margin a router asks for is the clearance it will use") {
  scav_profile const p{ profile() };
  OrthogonalRouter const ortho;
  StraightRouter const straight;
  CHECK(ortho.margin(p) == ortho_clearance(p));
  CHECK(straight.margin(p) == 0);
}

TEST_CASE("ortho: the profile-derived knobs are the two documented numbers") {
  scav_profile p{ profile() };
  CHECK(ortho_bend_penalty(p) == p.rank_sep);
  CHECK(ortho_clearance(p) == imax(p.pad, p.node_sep / 3));

  // Two clearances fit between boxes one node separation apart.
  CHECK((2 * ortho_clearance(p)) < p.node_sep);

  // A third of `node_sep` where that exceeds `pad`.
  p.pad = (p.node_sep / 3) - 1;
  CHECK(ortho_clearance(p) == (p.node_sep / 3));

  // Both knobs floor at 1.
  p.rank_sep = 0;
  p.node_sep = 0;
  p.pad = 0;
  CHECK(ortho_bend_penalty(p) == 1);
  CHECK(ortho_clearance(p) == 1);
}

TEST_CASE("ortho: a glyph inscribed in its box is met at the middle of a face") {
  scav_rect const dot{ rect(0, 0, 100, 100) };
  CHECK((ortho_attach_box(pt(900, 10), dot, 8, true, 0) == pt(100, 50)));
  CHECK((ortho_attach_box(pt(900, 90), dot, 8, true, 0) == pt(100, 50)));
  CHECK((ortho_attach_box(pt(10, -900), dot, 8, true, 0) == pt(50, 0)));
  // With `inscribed` false, the same box projects the target onto the face.
  CHECK((ortho_attach_box(pt(900, 10), dot, 8, false, 0) == pt(100, 10)));

  // On an odd face the midpoint rounds down: 101 / 2 = 50.
  scav_rect const odd{ rect(0, 0, 101, 101) };
  CHECK((ortho_attach_box(pt(900, 10), odd, 8, true, 0) == pt(101, 50)));
  CHECK((ortho_attach_box(pt(900, 90), odd, 8, true, 0) == pt(101, 50)));
  CHECK((ortho_attach_box(pt(10, -900), odd, 8, true, 0) == pt(50, 0)));
  CHECK((ortho_attach_box(pt(90, -900), odd, 8, true, 0) == pt(50, 0)));

  // The spread leaves two departures on an inscribed midpoint.
  PodVector<scav_rect> const boxes{ dot };
  PodVector<uint8_t> const inscribed{ 1 };
  PodVector<RouteNet> const nets{
    { .src = pt(50, 50), .dst = pt(900, 10), .src_obstacle = 0 },
    { .src = pt(50, 50), .dst = pt(900, 90), .src_obstacle = 0 },
  };
  PodVector<scav_point> at{ pt(100, 50), pt(900, 10), pt(100, 50), pt(900, 90) };
  ortho_spread_attachments(boxes, seats_of(nets, inscribed), aims(nets), 8, 0, at);
  CHECK((at[0] == pt(100, 50)));
  CHECK((at[2] == pt(100, 50)));
}

namespace {

// `in` with its region, obstacles, net ends and waypoints moved by (`dx`, `dy`).
RouteInput shifted(RouteInput const &in, int32_t dx, int32_t dy) {
  RouteInput out{ in };
  out.region.x += dx;
  out.region.y += dy;
  for (scav_rect &r : out.obstacles) {
    r.x += dx;
    r.y += dy;
  }
  for (RouteNet &n : out.nets) {
    n.src.x += dx;
    n.src.y += dy;
    n.dst.x += dx;
    n.dst.y += dy;
  }
  for (scav_point &w : out.waypoints) {
    w.x += dx;
    w.y += dy;
  }
  return out;
}

// Four boxes: two facing, one inscribed, three with 75-unit corner arcs. Four nets,
// one through a waypoint, several sharing a box.
RouteInput busy_frame() {
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 4000, 3000);
  in.obstacles = { rect(400, 400, 800, 600),
                   rect(2400, 400, 800, 600),
                   rect(1400, 1600, 900, 600),
                   rect(3000, 1800, 400, 400) };
  in.inscribed = { 0, 0, 0, 1 };
  in.corner = { 75, 75, 75, 0 };
  in.waypoints = { pt(2800, 1300) };
  in.nets = {
    { .src = pt(800, 700), .dst = pt(2800, 700), .src_obstacle = 0, .dst_obstacle = 1 },
    { .src = pt(2800, 700),
      .dst = pt(1850, 1900),
      .src_obstacle = 1,
      .dst_obstacle = 2,
      .waypoint_off = 0,
      .waypoint_len = 1 },
    { .src = pt(1850, 1900), .dst = pt(800, 700), .src_obstacle = 2, .dst_obstacle = 0 },
    { .src = pt(3200, 2000), .dst = pt(2800, 700), .src_obstacle = 3, .dst_obstacle = 1 }
  };
  return in;
}

}  // namespace

TEST_CASE("ortho: routing is the same question shifted, which is what reuse rests on") {
  RouteInput const base{ busy_frame() };
  RouteOutput want;
  ORTHO.route(base, want);
  REQUIRE(want.net_points.size() == base.nets.size());
  // Every net routes without failure, with at least one bend in total.
  int32_t bends{ 0 };
  for (uint32_t n = 0; n < want.metrics.size(); ++n) {
    REQUIRE(want.metrics[n].failed == RouteFailure::None);
    bends += route_bends(want, n);
  }
  REQUIRE(bends > 0);

  for (auto const [dx, dy] : { std::pair<int32_t, int32_t>{ 1, 0 },
                               { 0, 1 },
                               { 17, 0 },
                               { 0, 17 },
                               { 96, 96 },
                               { 1000, 2000 },
                               { 5, 7 },
                               { 100000, 100000 } }) {
    CAPTURE(dx);
    CAPTURE(dy);
    RouteOutput got;
    ORTHO.route(shifted(base, dx, dy), got);
    REQUIRE(got.points.size() == want.points.size());
    REQUIRE(got.net_points.size() == want.net_points.size());
    for (uint32_t i = 0; i < want.points.size(); ++i) {
      CAPTURE(i);
      CHECK(got.points[i].x == (want.points[i].x + dx));
      CHECK(got.points[i].y == (want.points[i].y + dy));
    }
    for (uint32_t n = 0; n < want.net_points.size(); ++n) {
      CAPTURE(n);
      CHECK(got.net_points[n].off == want.net_points[n].off);
      CHECK(got.net_points[n].len == want.net_points[n].len);
      CHECK(got.metrics[n].reseated == want.metrics[n].reseated);
      CHECK(got.metrics[n].failed == want.metrics[n].failed);
    }
  }
}

TEST_CASE("ortho: a named face is the face, wherever the other end lies") {
  // A pinned face overrides the separation rule; the position along the face is still
  // the projection.
  scav_rect const r{ rect(1000, 1000, 800, 600) };
  int32_t const clear{ 96 };
  for (scav_point const aim : { pt(5000, 1200),
                                pt(-5000, 1200),
                                pt(1400, 5000),
                                pt(1400, -5000),
                                pt(1400, 1300) }) {
    CAPTURE(aim.x);
    CAPTURE(aim.y);
    CHECK(ortho_attach_face(aim, r, clear, false, 0, 0).x == 1000);  // left
    CHECK(ortho_attach_face(aim, r, clear, false, 0, 1).x == 1800);  // right
    CHECK(ortho_attach_face(aim, r, clear, false, 0, 2).y == 1000);  // top
    CHECK(ortho_attach_face(aim, r, clear, false, 0, 3).y == 1600);  // bottom
    // Along the face, the projection held off both corners.
    scav_point const left{ ortho_attach_face(aim, r, clear, false, 0, 0) };
    CHECK(left.y >= (1000 + clear));
    CHECK(left.y <= (1600 - clear));
    scav_point const top{ ortho_attach_face(aim, r, clear, false, 0, 2) };
    CHECK(top.x >= (1000 + clear));
    CHECK(top.x <= (1800 - clear));
  }
  // A corner arc insets further than the clearance does, and an inscribed
  // glyph takes the face midpoint whatever it was aimed at.
  CHECK(ortho_attach_face(pt(5000, 1010), r, clear, false, 200, 0).y == 1200);
  CHECK(ortho_attach_face(pt(5000, 1010), r, clear, true, 0, 0).y == 1300);
  CHECK(ortho_attach_face(pt(5000, 1010), r, clear, true, 0, 2).x == 1400);
}

TEST_CASE("ortho: a pinned face moves the seat and nothing else about the net") {
  RouteInput in{ busy_frame() };
  RouteOutput loose;
  ORTHO.route(in, loose);
  REQUIRE(loose.net_points.size() == in.nets.size());

  // Net 0's departure, pinned to each face in turn, seats on that face.
  for (uint32_t face = 0; face < 4; ++face) {
    CAPTURE(face);
    RouteInput pinned{ in };
    pinned.nets[0].src_face = face;
    RouteOutput out;
    ORTHO.route(pinned, out);
    REQUIRE(out.net_points[0].len >= 2);
    scav_point const seat{ out.points[out.net_points[0].off] };
    scav_rect const &box{ in.obstacles[in.nets[0].src_obstacle] };
    switch (face) {
      case 0: CHECK(seat.x == box.x); break;
      case 1: CHECK(seat.x == (box.x + box.w)); break;
      case 2: CHECK(seat.y == box.y); break;
      default: CHECK(seat.y == (box.y + box.h)); break;
    }
  }
  // INVALID routes the same as the unpinned net.
  RouteInput same{ in };
  same.nets[0].src_face = INVALID;
  RouteOutput again;
  ORTHO.route(same, again);
  REQUIRE(again.points.size() == loose.points.size());
  for (uint32_t i = 0; i < loose.points.size(); ++i) {
    CHECK(again.points[i].x == loose.points[i].x);
    CHECK(again.points[i].y == loose.points[i].y);
  }
}

TEST_CASE("ortho: a face with no effect routes exactly as no face does") {
  // Each end naming a box has an idle face, the one the rule seats it on; busy_frame
  // also has faces that move a seat.
  RouteInput const in{ busy_frame() };
  RouteOutput loose;
  ORTHO.route(in, loose);
  uint32_t idle{ 0 };
  uint32_t effective{ 0 };
  for (uint32_t n = 0; n < in.nets.size(); ++n) {
    for (uint32_t end = 0; end < 2; ++end) {
      CAPTURE(n);
      CAPTURE(end);
      uint32_t const mask{ ORTHO.effective_faces(in, n, end) };
      CHECK(mask < 16U);
      CHECK(mask != 15U);
      for (uint32_t face = 0; face < 4; ++face) {
        if (((mask >> face) & 1U) != 0) {
          ++effective;
          continue;
        }
        CAPTURE(face);
        RouteInput pinned{ in };
        ((end == 0) ? pinned.nets[n].src_face : pinned.nets[n].dst_face) = face;
        RouteOutput out;
        ORTHO.route(pinned, out);
        REQUIRE(out.points.size() == loose.points.size());
        bool same{ true };
        for (uint32_t i = 0; i < out.points.size(); ++i) {
          same = same && (out.points[i] == loose.points[i]);
        }
        CHECK(same);
        ++idle;
      }
    }
  }
  CHECK(idle >= (2 * in.nets.size()));
  CHECK(effective > 0);
}

TEST_CASE("ortho: a face too short to seat on, or an end naming no box, has no effect") {
  // A bar wide and thin: its left and right faces are declined, leaving top and
  // bottom as the only faces a pin could move a departure to.
  RouteInput in;
  in.profile = profile();
  int32_t const clear{ ortho_clearance(in.profile) };
  in.region = rect(0, 0, 8000, 4000);
  in.obstacles = { rect(1000, 2000, 800, clear) };
  in.nets = { { .src = pt(1400, 2000 + (clear / 2)),
                .dst = pt(6000, 2000 + (clear / 2)),
                .src_obstacle = 0 } };
  CHECK(ORTHO.effective_faces(in, 0, 0) == 0b1100U);
  CHECK(ORTHO.effective_faces(in, 0, 1) == 0U);
  StraightRouter const straight;
  CHECK(straight.effective_faces(in, 0, 0) == 0U);
}

TEST_CASE("ortho: the radix open list pops in the order one heap over every entry does" *
          doctest::test_suite("full")) {
  // Pushes between pops, some below the least popped `f`, and `f` crowded onto a few
  // values, `g` and node deciding often. The reference is a scan for the least.
  OrthoRadixHeap h;
  PodVector<OrthoFrontierEntry> all;
  uint32_t wrong{ 0 };
  uint32_t below{ 0 };
  uint32_t node{ 0 };
  uint32_t x{ 20'261'001 };
  auto const next = [&x](uint32_t n) {
    x = (x * 1'664'525U) + 1'013'904'223U;
    return (x >> 8U) % n;
  };
  auto const least_of = [&all]() {
    size_t least{ 0 };
    for (size_t i = 1; i < all.size(); ++i) {
      OrthoFrontierEntry const &a{ all[i] };
      OrthoFrontierEntry const &b{ all[least] };
      bool less{ a.node < b.node };
      if (a.g != b.g) { less = a.g < b.g; }
      if (a.f != b.f) { less = a.f < b.f; }
      least = less ? i : least;
    }
    return least;
  };
  for (uint32_t trial = 0; trial < 200; ++trial) {
    ortho_open_clear(h);
    all.clear();
    Wide floor{ static_cast<Wide>(next(64)) - 32 };
    for (uint32_t step = 0; step < 300; ++step) {
      uint32_t const pushes{ next(4) };
      for (uint32_t i = 0; i < pushes; ++i) {
        bool const low{ next(16) == 0 };
        Wide const spread{ (next(5) == 0) ? Wide{ 1000 } : Wide{ 1 } };
        Wide const f{ low ? (floor - 1 - static_cast<Wide>(next(3)))
                          : (floor + (static_cast<Wide>(next(8)) * spread)) };
        below += low ? 1U : 0U;
        OrthoFrontierEntry const e{ .f = f,
                                    .g = static_cast<Wide>(next(4)),
                                    .node = node++ };
        ortho_open_push(h, e);
        all.push_back(e);
      }
      if (all.empty() || (next(3) == 0)) { continue; }
      size_t const least{ least_of() };
      OrthoFrontierEntry const got{ ortho_open_pop(h) };
      wrong += (got.node != all[least].node) ? 1U : 0U;
      floor = got.f;
      all.erase(all.begin() + static_cast<std::ptrdiff_t>(least));
    }
    while (!all.empty()) {
      CHECK(!ortho_open_empty(h));
      size_t const least{ least_of() };
      wrong += (ortho_open_pop(h).node != all[least].node) ? 1U : 0U;
      all.erase(all.begin() + static_cast<std::ptrdiff_t>(least));
    }
    CHECK(ortho_open_empty(h));
  }
  CHECK(wrong == 0);
  CHECK(below > 0);
}

TEST_CASE("ortho: a loop's seats keep to one side of a point end on its face") {
  // A port in the middle of the right face: both seats take the run on one side of it,
  // a pitch clear.
  int32_t const clear{ 50 };
  int32_t const pitch{ 200 };
  PodVector<scav_rect> const boxes{ rect(0, 0, 2000, 1000) };
  PodVector<int32_t> const corner{ 0 };
  PodVector<RouteNet> const nets{ { .src = pt(1000, 500),
                                    .dst = pt(1000, 500),
                                    .src_obstacle = 0,
                                    .dst_obstacle = 0,
                                    .loop = 256 },
                                  { .src = pt(2000, 500), .dst = pt(3000, 500) } };
  PodVector<scav_point> at{ pt(2000, 400), pt(2000, 600), pt(3000, 500), pt(2000, 500) };
  ortho_seat_loops(nets, boxes, seats_of(nets, {}, corner), {}, clear, pitch, at);
  CHECK(at[0].x == 2000);
  CHECK(at[1].x == 2000);
  CHECK((at[0].y < 500) == (at[1].y < 500));
  for (uint32_t end = 0; end < 2; ++end) {
    CAPTURE(end);
    CHECK(imax(at[end].y - 500, 500 - at[end].y) >= pitch);
  }
  CHECK(imax(at[0].y - at[1].y, at[1].y - at[0].y) == pitch);
}

TEST_CASE("ortho: a loop's seats keep out of an occupied span on its face") {
  // The middle of the right face is occupied: both seats take one side of it.
  int32_t const clear{ 50 };
  int32_t const pitch{ 200 };
  PodVector<scav_rect> const boxes{ rect(0, 0, 2000, 1000) };
  PodVector<int32_t> const corner{ 0 };
  PodVector<RouteNet> const nets{ { .src = pt(1000, 500),
                                    .dst = pt(1000, 500),
                                    .src_obstacle = 0,
                                    .dst_obstacle = 0,
                                    .loop = 256 } };
  std::vector<OccupiedSpan> const occupied{
    { .obstacle = 0, .face = 1, .lo = 300, .len = 400 }
  };
  PodVector<scav_point> at{ pt(2000, 400), pt(2000, 600) };
  ortho_seat_loops(nets, boxes, seats_of(nets, {}, corner), occupied, clear, pitch, at);
  for (uint32_t end = 0; end < 2; ++end) {
    CAPTURE(end);
    CHECK(at[end].x == 2000);
    CHECK(((at[end].y <= 300) || (at[end].y >= 700)));
  }
  CHECK((at[0].y <= 300) == (at[1].y <= 300));
}

TEST_CASE("ortho: a seat in an occupied span moves to its face's nearest free position") {
  // Arrivals level with the span's middle and near its low end; a face wholly occupied
  // sends its seat to another face.
  int32_t const clear{ 50 };
  PodVector<scav_rect> const boxes{ rect(0, 0, 2000, 1000), rect(4000, 0, 1000, 1000) };
  PodVector<int32_t> const corner{ 0, 0 };
  PodVector<RouteNet> const nets{
    { .src = pt(4500, 500), .dst = pt(1000, 500), .src_obstacle = 1, .dst_obstacle = 0 },
    { .src = pt(3000, 330), .dst = pt(1000, 500), .dst_obstacle = 0 }
  };
  std::vector<OccupiedSpan> occupied{
    { .obstacle = 0, .face = 1, .lo = 300, .len = 260 }
  };
  PodVector<scav_point> at{ pt(4000, 500), pt(2000, 500), pt(3000, 330), pt(2000, 330) };
  PodVector<scav_point> toward{ at };
  PodVector<int32_t> stuck;
  ortho_clear_occupied(nets,
                       boxes,
                       seats_of(nets, {}, corner),
                       toward,
                       occupied,
                       clear,
                       at,
                       stuck);
  CHECK((at[1] == pt(2000, 560)));  // the nearer edge
  CHECK((at[0] == pt(4000, 560)));  // its level far end follows
  CHECK((at[3] == pt(2000, 300)));
  CHECK(stuck == PodVector<int32_t>{ 0, 0 });

  occupied = { { .obstacle = 0, .face = 1, .lo = -10, .len = 1020 } };
  at = { pt(4000, 500), pt(2000, 500), pt(3000, 330), pt(2000, 330) };
  toward = { pt(4000, 500), pt(2000, 500), pt(3000, 330), pt(1900, -500) };
  ortho_clear_occupied(nets,
                       boxes,
                       seats_of(nets, {}, corner),
                       toward,
                       occupied,
                       clear,
                       at,
                       stuck);
  CHECK(at[1].x != 2000);
  CHECK(at[3].y == 0);  // the top face, nearest its aim
  CHECK(stuck == PodVector<int32_t>{ 0, 0 });
}

TEST_CASE("ortho: seats cleared from one occupied span take different free positions") {
  // Two arrivals inside the span would both move to its low edge.
  PodVector<scav_rect> const boxes{ rect(1000, 0, 1000, 1000) };
  PodVector<RouteNet> const nets{
    { .src = pt(3000, 320), .dst = pt(1500, 500), .dst_obstacle = 0 },
    { .src = pt(3000, 400), .dst = pt(1500, 500), .dst_obstacle = 0 },
  };
  std::vector<OccupiedSpan> const occupied{
    { .obstacle = 0, .face = 1, .lo = 300, .len = 260 }
  };
  PodVector<scav_point> at{ pt(3000, 320), pt(2000, 320), pt(3000, 400), pt(2000, 400) };
  PodVector<scav_point> const toward{ at };
  PodVector<int32_t> stuck;
  ortho_clear_occupied(nets, boxes, seats_of(nets), toward, occupied, 8, at, stuck);
  CHECK((at[1] == pt(2000, 300)));
  CHECK(at[3].x == 2000);
  CHECK(at[3].y != 300);
  CHECK(((at[3].y <= 300) || (at[3].y >= 560)));
  CHECK(stuck == PodVector<int32_t>{ 0, 0 });
}

TEST_CASE(
    "ortho: a net kept apart from an earlier one goes round it where a way is open") {
  // Net 0 runs down from `A` to the region's foot; net 1 runs across from the right edge
  // to the left, through net 0's line unless it goes round `A`'s top.
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 4000, 3000);
  in.obstacles.push_back(rect(1500, 500, 1000, 600));
  RouteNet down{ .src = pt(2000, 800), .dst = pt(2000, 3000) };
  down.src_obstacle = 0;
  in.nets.push_back(down);
  in.nets.push_back({ .src = pt(4000, 2000), .dst = pt(0, 2000) });
  auto const knots = [](RouteOutput const &out) {
    uint32_t n{ 0 };
    scav_span const a{ out.net_points[0] };
    scav_span const b{ out.net_points[1] };
    for (uint32_t i = 0; (i + 1) < a.len; ++i) {
      scav_point const p{ out.points[a.off + i] };
      scav_point const q{ out.points[a.off + i + 1] };
      for (uint32_t j = 0; (j + 1) < b.len; ++j) {
        scav_point const r{ out.points[b.off + j] };
        scav_point const t{ out.points[b.off + j + 1] };
        bool const x_meet{ (imin(p.x, q.x) <= imax(r.x, t.x)) &&
                           (imin(r.x, t.x) <= imax(p.x, q.x)) };
        bool const y_meet{ (imin(p.y, q.y) <= imax(r.y, t.y)) &&
                           (imin(r.y, t.y) <= imax(p.y, q.y)) };
        if (x_meet && y_meet) { ++n; }
      }
    }
    return n;
  };

  RouteOutput free;
  ORTHO.route(in, free);
  REQUIRE(free.net_points.size() == 2);
  CHECK(knots(free) == 1);

  in.nets[1].apart = 0;
  RouteOutput apart;
  ORTHO.route(in, apart);
  REQUIRE(apart.net_points.size() == 2);
  CHECK(apart.metrics[1].failed == RouteFailure::None);
  CHECK(knots(apart) == 0);
  scav_span const across{ apart.net_points[1] };
  for (uint32_t k = 0; k < across.len; ++k) {
    CHECK(apart.points[across.off + k].y <= 2000);
  }

  // `A` in the region's top right corner: the way round is narrower than the bumpers, so
  // net 1 goes round without them and says so.
  in.obstacles[0] = rect(3000, 0, 1000, 1100);
  in.nets[0].src = pt(3500, 800);
  in.nets[0].dst = pt(3500, 3000);
  in.nets[1].seg = 7;
  auto const traced = [&](RouteOutput &out, TraceKind kind) {
    TraceRecord trace;
    trace_sink_set(&trace);
    ORTHO.route(in, out);
    trace_sink_set(nullptr);
    return std::ranges::count_if(trace.events(), [kind](TraceEvent const &e) {
      return (e.kind == kind) && (e.seg.seg == 7);
    });
  };
  RouteOutput tight;
  CHECK(traced(tight, TraceKind::RouteReseated) == 1);
  REQUIRE(tight.net_points.size() == 2);
  CHECK(tight.metrics[1].failed == RouteFailure::None);
  CHECK(knots(tight) == 0);

  // `A` past the region's top right corner: no way round at all, so net 1 crosses and says
  // so.
  in.obstacles[0] = rect(3000, -100, 1100, 1200);
  RouteOutput walled;
  CHECK(traced(walled, TraceKind::RouteCrossed) == 1);
  REQUIRE(walled.net_points.size() == 2);
  CHECK(walled.metrics[1].failed == RouteFailure::None);
  CHECK(knots(walled) == 1);
}

TEST_CASE("ortho: a loop from a box to a point on its face runs its reach out") {
  // From the box to a point on each face in turn, and from the point back to the box.
  scav_rect const box{ rect(2000, 2000, 1000, 600) };
  std::array<scav_point, 4> const on{ pt(2000, 2450),
                                      pt(3000, 2450),
                                      pt(2800, 2000),
                                      pt(2800, 2600) };
  for (uint32_t face = 0; face < 4; ++face) {
    for (bool const from_box : { true, false }) {
      CAPTURE(face);
      CAPTURE(from_box);
      RouteInput in;
      in.profile = profile();
      in.region = rect(0, 0, 5000, 5000);
      in.obstacles.push_back(box);
      RouteNet net{ .src = pt(2500, 2300), .dst = on[face], .loop = 256 };
      net.src_obstacle = 0;
      if (!from_box) {
        net = { .src = on[face], .dst = pt(2500, 2300), .loop = 256 };
        net.dst_obstacle = 0;
      }
      in.nets.push_back(net);
      RouteOutput out;
      ORTHO.route(in, out);
      REQUIRE(out.metrics.size() == 1);
      CHECK(out.metrics[0].failed == RouteFailure::None);
      scav_span const loop{ out.net_points[0] };
      REQUIRE(loop.len >= 2);
      int32_t reach{ 0 };
      for (uint32_t k = 0; k < loop.len; ++k) {
        scav_point const a{ out.points[loop.off + k] };
        reach = imax(reach,
                     imax(imax(box.x - a.x, a.x - (box.x + box.w)),
                          imax(box.y - a.y, a.y - (box.y + box.h))));
      }
      CHECK(reach == 256);
      scav_point const far{ from_box ? out.points[loop.off + loop.len - 1]
                                     : out.points[loop.off] };
      CHECK(far.x == on[face].x);
      CHECK(far.y == on[face].y);
    }
  }
}

TEST_CASE("ortho: a loop between two points on one face of its box runs its reach out") {
  scav_rect const box{ rect(2000, 2000, 1000, 600) };
  std::array<std::array<scav_point, 2>, 4> const on{ { { pt(2000, 2150), pt(2000, 2450) },
                                                       { pt(3000, 2150), pt(3000, 2450) },
                                                       { pt(2300, 2000), pt(2700, 2000) },
                                                       { pt(2300, 2600),
                                                         pt(2700, 2600) } } };
  for (uint32_t face = 0; face < 4; ++face) {
    CAPTURE(face);
    RouteInput in;
    in.profile = profile();
    in.region = rect(0, 0, 5000, 5000);
    in.obstacles.push_back(box);
    in.nets.push_back(
        { .src = on[face][0], .dst = on[face][1], .loop = 256, .loop_box = 0 });
    RouteOutput out;
    ORTHO.route(in, out);
    REQUIRE(out.metrics.size() == 1);
    CHECK(out.metrics[0].failed == RouteFailure::None);
    scav_span const loop{ out.net_points[0] };
    REQUIRE(loop.len >= 2);
    int32_t reach{ 0 };
    for (uint32_t k = 0; k < loop.len; ++k) {
      scav_point const a{ out.points[loop.off + k] };
      reach = imax(reach,
                   imax(imax(box.x - a.x, a.x - (box.x + box.w)),
                        imax(box.y - a.y, a.y - (box.y + box.h))));
    }
    CHECK(reach == 256);
    CHECK(loop.len == 4);
  }
}

TEST_CASE(
    "ortho: a loop's reach stops a box clearance short of a neighbour beyond its face") {
  // `B` stands 288 right of the box, across the loop's span on its right face.
  scav_rect const box{ rect(2000, 2000, 1000, 600) };
  scav_rect const near{ rect(3288, 2100, 400, 400) };
  RouteInput in;
  in.profile = profile();
  in.region = rect(0, 0, 5000, 5000);
  in.obstacles = { box, near };
  in.nets.push_back(
      { .src = pt(3000, 2150), .dst = pt(3000, 2450), .loop = 256, .loop_box = 0 });
  RouteOutput out;
  ORTHO.route(in, out);
  REQUIRE(out.metrics.size() == 1);
  CHECK(out.metrics[0].failed == RouteFailure::None);
  scav_span const loop{ out.net_points[0] };
  int32_t far{ 0 };
  for (uint32_t k = 0; k < loop.len; ++k) { far = imax(far, out.points[loop.off + k].x); }
  CHECK(far == (near.x - box_clearance(in.profile)));
}

TEST_CASE("ortho: an unpinned loop takes its box's least-used face, the right on a tie") {
  // Point ends on the faces in turn: right, then bottom, then top are used up, and with
  // one on every face the tie goes back to the right.
  scav_rect const box{ rect(2000, 2000, 1000, 600) };
  std::array<scav_point, 4> const mid{ pt(2000, 2300),
                                       pt(3000, 2300),
                                       pt(2500, 2000),
                                       pt(2500, 2600) };
  std::array<scav_point, 4> const away{ pt(0, 2300),
                                        pt(5000, 2300),
                                        pt(2500, 0),
                                        pt(2500, 5000) };
  struct Case {
    PodVector<uint32_t> used;
    uint32_t face;
  };
  std::vector<Case> const cases{ { .used = {}, .face = 1 },
                                 { .used = { 1 }, .face = 3 },
                                 { .used = { 1, 3 }, .face = 2 },
                                 { .used = { 1, 3, 2 }, .face = 0 },
                                 { .used = { 0, 1, 2, 3 }, .face = 1 } };
  for (Case const &k : cases) {
    CAPTURE(k.used.size());
    RouteInput in;
    in.profile = profile();
    in.region = rect(0, 0, 5000, 5000);
    in.obstacles.push_back(box);
    in.nets.push_back({ .src = pt(2500, 2300),
                        .dst = pt(2500, 2300),
                        .src_obstacle = 0,
                        .dst_obstacle = 0,
                        .loop = 256 });
    for (uint32_t const face : k.used) {
      in.nets.push_back({ .src = mid[face], .dst = away[face] });
    }
    RouteOutput out;
    ORTHO.route(in, out);
    REQUIRE(out.net_points.size() == in.nets.size());
    scav_span const loop{ out.net_points[0] };
    REQUIRE(loop.len >= 2);
    std::array<scav_point, 2> const ends{ out.points[loop.off],
                                          out.points[loop.off + loop.len - 1] };
    for (scav_point const &e : ends) {
      std::array<bool, 4> const on{ e.x == box.x,
                                    e.x == (box.x + box.w),
                                    e.y == box.y,
                                    e.y == (box.y + box.h) };
      CHECK(on[k.face]);
    }
  }
}
