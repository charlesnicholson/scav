// The lane room the size stage reserved at each rank boundary, read against the routes
// drawn through it and closed where they leave it empty.

#include "layout/reclaim.h"

#include "layout/trace.h"
#include "scav/scav_layout.h"
#include "scav_int.h"
#include "scav_pod_vector.h"
#include "scav_stable_sort.h"

#include <algorithm>
#include <array>
#include <cstdint>

namespace scav {

namespace {

// Frame `m`'s ranks run down the page: along them is y, across them x.
bool runs_down(SubmachineOrders const &o, uint32_t m) {
  return (m < o.sub_down.size()) && (o.sub_down[m] != 0);
}

// A rect's extent on one axis: x when `on_y` is false.
struct Extent {
  int32_t lo, hi;
};
Extent extent_of(scav_rect const &r, bool on_y) {
  return on_y ? Extent{ .lo = r.y, .hi = r.y + r.h }
              : Extent{ .lo = r.x, .hi = r.x + r.w };
}

int32_t along_of(scav_point at, bool on_y) { return on_y ? at.y : at.x; }

bool inside_closed(scav_rect const &b, scav_point p) {
  return (p.x >= b.x) && (p.x <= (b.x + b.w)) && (p.y >= b.y) && (p.y <= (b.y + b.h));
}

// The box frame `m`'s routes stay inside: its owner's, or the frame's own at the root.
scav_rect frame_bound(Chart const &c, SizedLayout const &z, uint32_t m) {
  StateId const owner{ c.submachines[m].owner };
  return (owner.v == INVALID) ? z.sub[m] : z.state[owner.v];
}

// Room `room`'s gap along its frame's ranks, root-absolute.
Extent gap_of(SizedLayout const &z, LaneRoom const &room) {
  int32_t const base{ along_of(z.node[room.anchor], room.down != 0) };
  return { .lo = base + room.lo, .hi = base + room.hi };
}

// The distinct places along the ranks of frame `m`'s route segments that run across them
// strictly inside `gap`, outside every child state's box.
uint32_t lanes_in(Chart const &c,
                  SubmachineOrders const &o,
                  SizedLayout const &z,
                  Routes const &r,
                  uint32_t m,
                  Extent gap,
                  PodVector<int32_t> &at) {
  bool const down{ runs_down(o, m) };
  scav_rect const bound{ frame_bound(c, z, m) };
  Extent const across{ extent_of(z.sub[m], !down) };
  auto const inside = [](scav_rect const &b, scav_point p) {
    return (p.x > b.x) && (p.x < (b.x + b.w)) && (p.y > b.y) && (p.y < (b.y + b.h));
  };
  at.clear();
  for (scav_span const &span : r.route) {
    for (uint32_t k = 1; k < span.len; ++k) {
      scav_point const a{ r.points[span.off + k - 1] };
      scav_point const b{ r.points[span.off + k] };
      int32_t const pa{ along_of(a, down) };
      if ((pa != along_of(b, down)) || (pa <= gap.lo) || (pa >= gap.hi)) { continue; }
      int32_t const qa{ along_of(a, !down) };
      int32_t const qb{ along_of(b, !down) };
      if ((imax(qa, qb) < across.lo) || (imin(qa, qb) > across.hi)) { continue; }
      scav_point const mid{ .x = (a.x / 2) + (b.x / 2), .y = (a.y / 2) + (b.y / 2) };
      if (!inside_closed(bound, mid)) { continue; }
      bool deeper{ false };
      for (uint32_t st = 0; (st < c.states.size()) && !deeper; ++st) {
        deeper = (c.states[st].live != 0) && (c.states[st].parent.v == m) &&
                 inside(z.state[st], mid);
      }
      if (!deeper) { at.push_back(pa); }
    }
  }
  scav_stable_sort(at, [](int32_t a, int32_t b) { return a < b; });
  uint32_t distinct{ 0 };
  for (uint32_t i = 0; i < at.size(); ++i) {
    distinct += ((i == 0) || (at[i] != at[i - 1])) ? 1U : 0U;
  }
  return distinct;
}

// What a slab keeps its spacing from: a child state of the frame it cuts (`Box`), of
// another of the owner's regions (`Child`), a wall, band or face (`Wall`), or a route
// segment that does not run along the slab's axis (`Lane`).
enum class Kind : uint8_t { Box, Child, Wall, Lane };

// One item's extent along the slab's axis and across it; `component` and `rank` are a
// `Box`'s.
struct Item {
  int32_t lo, hi, cross_lo, cross_hi;
  uint32_t component, rank;
  Kind kind;
};

// The order a cut keeps: frame rank `rank` and order node `node`'s component. `along`
// where the slab runs along the frame's ranks, else across them.
struct Pivot {
  uint32_t node, rank;
  bool along;
};

// Per thread, the buffers the reclaim reuses.
struct Scratch {
  PodVector<Extent> blocked, free, comp_along, comp_cross, sorted;
  PodVector<Item> items;
  PodVector<uint32_t> comp, near_before, near_after;
  PodVector<uint8_t> sides, rank_sides;
  PodVector<int32_t> at;
};

Scratch &scratch() {
  thread_local Scratch s;
  return s;
}

// Per node of frame `m`, its connected component over the frame's edges, numbered from
// 0 in first-node order; returns the count.
uint32_t components_of(SubmachineOrders const &o, uint32_t m, PodVector<uint32_t> &comp) {
  Span const span{ o.sub_nodes[m] };
  Span const espan{ o.sub_edges[m] };
  comp.resize(span.len);
  for (uint32_t k = 0; k < span.len; ++k) { comp[k] = k; }
  auto const root = [&comp](uint32_t k) {
    while (comp[k] != k) {
      comp[k] = comp[comp[k]];
      k = comp[k];
    }
    return k;
  };
  for (uint32_t k = 0; k < espan.len; ++k) {
    OrderEdge const &e{ o.edges[espan.off + k] };
    uint32_t const a{ root(e.src - span.off) };
    uint32_t const b{ root(e.dst - span.off) };
    comp[imax(a, b)] = imin(a, b);
  }
  uint32_t count{ 0 };
  for (uint32_t k = 0; k < span.len; ++k) {
    uint32_t const top{ root(k) };
    comp[k] = (top == k) ? count++ : comp[top];
  }
  return count;
}

// `v` with slab `[cut - by, cut)` removed: from `cut` on, `by` less; inside it, its start.
int32_t shifted(int32_t v, int32_t cut, int32_t by) {
  if (v >= cut) { return v - by; }
  if (v > (cut - by)) { return cut - by; }
  return v;
}

struct Reclaim {
  Chart const &c;
  SubmachineOrders const &o;
  scav_spaces const &s;
  scav_profile const &p;
  SizedLayout &z;
  Routes &r;
  Scratch &sc;
  uint32_t pivot_comp{ INVALID };  // the pivot node's component in the cut frame

  // True where state `st` is `owner` or lies inside it.
  [[nodiscard]] bool within(uint32_t st, uint32_t owner) const {
    for (uint32_t at = st; at != INVALID;) {
      if (at == owner) { return true; }
      uint32_t const m{ c.states[at].parent.v };
      if (m == INVALID) { return false; }
      at = c.submachines[m].owner.v;
    }
    return false;
  }

  // State `owner`'s box, or the chart's where `owner` is INVALID.
  [[nodiscard]] scav_rect owner_box(uint32_t owner) const {
    return (owner == INVALID) ? z.chart : z.state[owner];
  }

  void push(Kind kind, scav_rect const &rect, bool y) {
    if ((rect.w < 0) || (rect.h < 0) || ((rect.w == 0) && (rect.h == 0))) { return; }
    Extent const a{ extent_of(rect, y) };
    Extent const x{ extent_of(rect, !y) };
    sc.items.push_back({ .lo = a.lo,
                         .hi = a.hi,
                         .cross_lo = x.lo,
                         .cross_hi = x.hi,
                         .component = INVALID,
                         .rank = INVALID,
                         .kind = kind });
  }

  // A rect's two faces across the axis, as zero-width walls.
  void push_faces(scav_rect const &rect, bool y) {
    Extent const a{ extent_of(rect, y) };
    Extent const x{ extent_of(rect, !y) };
    for (int32_t const at : { a.lo, a.hi }) {
      sc.items.push_back({ .lo = at,
                           .hi = at,
                           .cross_lo = x.lo,
                           .cross_hi = x.hi,
                           .component = INVALID,
                           .rank = INVALID,
                           .kind = Kind::Wall });
    }
  }

  // Region `m`'s children: each blocks a slab, and is a `Box` of the cut frame or a
  // `Child` of another region.
  void gather_region(uint32_t m, uint32_t frame, bool y) {
    if (m != frame) {
      sc.blocked.push_back(extent_of(z.sub[m], y));
      push(Kind::Wall, z.sub[m], y);
    }
    Span const nodes{ o.sub_nodes[m] };
    for (uint32_t k = 0; k < nodes.len; ++k) {
      OrderNode const &nd{ o.nodes[nodes.off + k] };
      if ((nd.kind != OrderKind::State) || (c.states[nd.subject].live == 0)) { continue; }
      scav_rect const &rect{ z.state[nd.subject] };
      sc.blocked.push_back(extent_of(rect, y));
      if (m != frame) {
        push(Kind::Child, rect, y);
        continue;
      }
      Extent const a{ extent_of(rect, y) };
      Extent const x{ extent_of(rect, !y) };
      sc.items.push_back({ .lo = a.lo,
                           .hi = a.hi,
                           .cross_lo = x.lo,
                           .cross_hi = x.hi,
                           .component = sc.comp[k],
                           .rank = nd.rank,
                           .kind = Kind::Box });
    }
  }

  // Fills `sc.blocked` with what a slab across `owner` along `y` may not cut, and
  // `sc.items` with what it keeps its spacing from; `frame` is the region it cuts.
  void gather(uint32_t owner, uint32_t frame, bool y, Pivot const &pivot) {
    sc.blocked.clear();
    sc.items.clear();
    Span const span{ o.sub_nodes[frame] };
    uint32_t const comps{ components_of(o, frame, sc.comp) };
    sc.comp_along.resize(comps);
    sc.comp_cross.resize(comps);
    sc.sides.resize(comps);
    pivot_comp = INVALID;
    if ((pivot.node >= span.off) && (pivot.node < (span.off + span.len))) {
      pivot_comp = sc.comp[pivot.node - span.off];
    }
    scav_rect const box{ owner_box(owner) };
    bool const chart{ owner == INVALID };

    if (chart) {
      if (c.root_submachine.v != INVALID) { gather_region(c.root_submachine.v, frame, y); }
    } else {
      Span const subs{ c.states[owner].submachines };
      for (uint32_t k = 0; k < subs.len; ++k) {
        uint32_t const m{ c.submachine_ids[subs.off + k].v };
        if (c.submachines[m].live != 0) { gather_region(m, frame, y); }
      }
      std::array<scav_rect, 5> const walls{ state_walls(z, owner) };
      for (uint32_t k = 0; k < walls.size(); ++k) {
        scav_rect const &wall{ walls[k] };
        if ((wall.w <= 0) || (wall.h <= 0)) { continue; }
        push(Kind::Wall, wall, y);
        // The top and bottom bands stretch along x, the side bands along y.
        bool const stretches{ (k < 2) ? !y : ((k < 4) && y) };
        if (!stretches) { sc.blocked.push_back(extent_of(wall, y)); }
      }
    }
    push_faces(box, y);
    push_faces(z.sub[frame], y);

    for (scav_span const &route : r.route) {
      for (uint32_t k = 0; k < route.len; ++k) {
        scav_point const a{ r.points[route.off + k] };
        if (chart || inside_closed(box, a)) {
          sc.blocked.push_back({ .lo = along_of(a, y), .hi = along_of(a, y) });
        }
        if (k == 0) { continue; }
        scav_point const b{ r.points[route.off + k - 1] };
        if (along_of(a, !y) == along_of(b, !y)) { continue; }  // runs along the axis
        scav_point const mid{ .x = (a.x / 2) + (b.x / 2), .y = (a.y / 2) + (b.y / 2) };
        if (!chart && !inside_closed(box, mid)) { continue; }
        sc.items.push_back({ .lo = imin(along_of(a, y), along_of(b, y)),
                             .hi = imax(along_of(a, y), along_of(b, y)),
                             .cross_lo = imin(along_of(a, !y), along_of(b, !y)),
                             .cross_hi = imax(along_of(a, !y), along_of(b, !y)),
                             .component = INVALID,
                             .rank = INVALID,
                             .kind = Kind::Lane });
      }
    }
    for (scav_port_slot const &slot : r.slots) {
      scav_point const at{ .x = slot.x, .y = slot.y };
      if (chart || inside_closed(box, at)) {
        sc.blocked.push_back({ .lo = along_of(at, y), .hi = along_of(at, y) });
      }
    }
    scav_stable_sort(sc.blocked, sc.sorted, [](Extent const &a, Extent const &b) {
      return (a.lo != b.lo) ? (a.lo < b.lo) : (a.hi < b.hi);
    });
  }

  // The most of `want` that slab `[b - want, b)` in free gap `[a, b]` of `owner` may take
  // while `owner` stays above its least size: 0 when it must stay.
  [[nodiscard]] Wide floor_of(uint32_t owner, bool y, Wide want) const {
    if (owner == INVALID) { return want; }
    scav_rect const &box{ z.state[owner] };
    scav_extent const natural{ (owner < z.natural.size())
                                   ? z.natural[owner]
                                   : scav_extent{ .w = box.w, .h = box.h } };
    int32_t const len{ y ? box.h : box.w };
    if (len != (y ? natural.h : natural.w)) { return 0; }  // seats grew it
    uint32_t const kind{ static_cast<uint32_t>(c.states[owner].kind) };
    Wide least{ y ? p.kind_min_h[kind] : p.kind_min_w[kind] };
    if (!y && (s.box_state != nullptr) && (owner < s.n_box_state)) {
      least = imax(least, Wide{ s.box_state[owner].min_w });
    }
    return imin(want, Wide{ len } - (least + (2 * Wide{ p.pad })));
  }

  // False where a route segment with one end moving does not run along the axis; else
  // bounds `most` so each end leg the slab shortens keeps `box_clearance` and its clear.
  bool routes_allow(uint32_t owner, bool y, int32_t a, int32_t b, Wide &most) const {
    scav_rect const box{ owner_box(owner) };
    bool const chart{ owner == INVALID };
    auto const moves = [&](scav_point at) {
      return (chart || inside_closed(box, at)) && (along_of(at, y) >= b);
    };
    for (uint32_t t = 0; t < r.route.size(); ++t) {
      scav_span const route{ r.route[t] };
      for (uint32_t k = 1; k < route.len; ++k) {
        scav_point const u{ r.points[route.off + k - 1] };
        scav_point const v{ r.points[route.off + k] };
        if ((moves(u) != moves(v)) && (along_of(u, !y) != along_of(v, !y))) {
          return false;
        }
      }
      if (route.len < 2) { continue; }
      for (uint32_t end = 0; end < 2; ++end) {
        uint32_t const tip{ (end == 0) ? route.off : (route.off + route.len - 1) };
        uint32_t const next{ (end == 0) ? (route.off + 1) : (route.off + route.len - 2) };
        scav_point const u{ r.points[tip] };
        scav_point const v{ r.points[next] };
        if ((along_of(u, !y) != along_of(v, !y)) || (moves(u) == moves(v))) { continue; }
        scav_point const still{ moves(u) ? v : u };
        scav_point const moved{ moves(u) ? u : v };
        if (along_of(still, y) > a) { continue; }  // the leg lengthens
        Wide clear{ box_clearance(p) };            // the router's least end leg
        if ((s.path_clear != nullptr) && (t < s.n_path_clear)) {
          clear =
              imax(clear, Wide{ (end == 0) ? s.path_clear[t].src : s.path_clear[t].dst });
        }
        most = imin(most, (Wide{ along_of(moved, y) } - along_of(still, y)) - clear);
      }
    }
    return true;
  }

  // False where the cut frame's states would lose their order or spacing: the pivot's
  // component keeps its ranks about the pivot, no other component spans the slab, and
  // two on either side keep `node_sep`, which bounds `most`.
  bool boxes_allow(Pivot const &pivot, int32_t a, int32_t b, Wide &most) {
    uint32_t const comps{ static_cast<uint32_t>(sc.comp_along.size()) };
    std::ranges::fill(sc.sides, uint8_t{ 0 });
    std::ranges::fill(sc.comp_along, Extent{ .lo = COORD_MAX, .hi = -COORD_MAX });
    std::ranges::fill(sc.comp_cross, Extent{ .lo = COORD_MAX, .hi = -COORD_MAX });
    sc.rank_sides.clear();
    for (Item const &item : sc.items) {
      if (item.kind != Kind::Box) { continue; }
      uint8_t at{ 0 };
      if (item.hi <= a) { at = 1; }
      if (item.lo >= b) { at = 2; }
      if (at == 0) { continue; }
      if (item.component == pivot_comp) {
        if (pivot.along) {
          if (((at == 1) && (item.rank > pivot.rank)) ||
              ((at == 2) && (item.rank <= pivot.rank))) {
            return false;
          }
        } else if (item.rank != pivot.rank) {
          if (item.rank >= sc.rank_sides.size()) {
            sc.rank_sides.resize(item.rank + 1, 0);
          }
          sc.rank_sides[item.rank] |= at;
          if (sc.rank_sides[item.rank] == 3) { return false; }
        }
        continue;
      }
      sc.sides[item.component] |= at;
      if (sc.sides[item.component] == 3) { return false; }
      Extent &e{ sc.comp_along[item.component] };
      e = { .lo = imin(e.lo, item.lo), .hi = imax(e.hi, item.hi) };
      Extent &x{ sc.comp_cross[item.component] };
      x = { .lo = imin(x.lo, item.cross_lo), .hi = imax(x.hi, item.cross_hi) };
    }
    for (uint32_t i = 0; i < comps; ++i) {
      if ((sc.sides[i] != 1) || (sc.comp_along[i].hi <= (Wide{ a } - p.node_sep))) {
        continue;
      }
      for (uint32_t j = 0; j < comps; ++j) {
        if ((sc.sides[j] != 2) || (sc.comp_along[j].lo >= (Wide{ b } + p.node_sep)) ||
            (sc.comp_cross[i].hi <= sc.comp_cross[j].lo) ||
            (sc.comp_cross[j].hi <= sc.comp_cross[i].lo)) {
          continue;
        }
        most =
            imin(most, (Wide{ sc.comp_along[j].lo } - sc.comp_along[i].hi) - p.node_sep);
      }
    }
    return true;
  }

  // Bounds `most` so lanes keep `box_clearance` from boxes and walls and the nudge's
  // pitch from each other; a lane inside a child state moves with it.
  void lanes_allow(int32_t a, int32_t b, Wide &most) {
    int32_t const clear{ box_clearance(p) };
    int32_t const pitch{ imax(route_clearance(p), p.font_size_grid) };
    Wide const reach{ imax(clear, pitch) };
    sc.near_before.clear();
    sc.near_after.clear();
    for (uint32_t i = 0; i < sc.items.size(); ++i) {
      Item const &item{ sc.items[i] };
      if ((item.hi <= a) && (item.hi > (Wide{ a } - reach))) {
        sc.near_before.push_back(i);
      }
      if ((item.lo >= b) && (item.lo < (Wide{ b } + reach))) {
        sc.near_after.push_back(i);
      }
    }
    auto const drop_held = [&](PodVector<uint32_t> &near) {
      PodVector<uint32_t> const all{ near };
      near.clear();
      for (uint32_t const i : all) {
        Item const &lane{ sc.items[i] };
        bool const held{ (lane.kind == Kind::Lane) &&
                         std::ranges::any_of(all, [&](uint32_t j) {
                           Item const &box{ sc.items[j] };
                           return ((box.kind == Kind::Box) || (box.kind == Kind::Child)) &&
                                  (lane.lo > box.lo) && (lane.hi < box.hi) &&
                                  (lane.cross_lo > box.cross_lo) &&
                                  (lane.cross_hi < box.cross_hi);
                         }) };
        if (!held) { near.push_back(i); }
      }
    };
    drop_held(sc.near_before);
    drop_held(sc.near_after);
    for (uint32_t const i : sc.near_before) {
      Item const &u{ sc.items[i] };
      for (uint32_t const j : sc.near_after) {
        Item const &v{ sc.items[j] };
        Wide const gap{ Wide{ v.lo } - u.hi };
        if ((u.kind == Kind::Lane) && (v.kind == Kind::Lane)) {
          if ((u.cross_lo <= v.cross_hi) && (v.cross_lo <= u.cross_hi)) {
            most = imin(most, gap - pitch);
          }
        } else if ((u.kind == Kind::Lane) || (v.kind == Kind::Lane)) {
          if ((Wide{ u.cross_hi } > (Wide{ v.cross_lo } - clear)) &&
              (Wide{ u.cross_lo } < (Wide{ v.cross_hi } + clear))) {
            most = imin(most, gap - clear);
          }
        }
      }
    }
  }

  // The most of `want` that slab `[b - want, b)` in free gap `[a, b]` of `owner` may
  // remove; `why` names what held it below `want`.
  int32_t limit(uint32_t owner,
                bool y,
                Pivot const &pivot,
                int32_t a,
                int32_t b,
                int32_t want,
                LaneLimit &why) {
    Wide most{ floor_of(owner, y, want) };
    if (most < want) { why = LaneLimit::Floor; }
    if (most <= 0) { return 0; }
    if (!routes_allow(owner, y, a, b, most)) {
      why = LaneLimit::Border;
      return 0;
    }
    if (!boxes_allow(pivot, a, b, most)) {
      why = LaneLimit::Spacing;
      return 0;
    }
    Wide const ends{ most };
    lanes_allow(a, b, most);
    if (most < ends) { why = LaneLimit::Spacing; }
    return static_cast<int32_t>(imax(most, Wide{ 0 }));
  }

  // Removes slab `[cut - by, cut)` along `y` from `owner` and everything inside it.
  void shift(uint32_t owner, bool y, int32_t cut, int32_t by) {
    scav_rect const box{ owner_box(owner) };
    bool const chart{ owner == INVALID };
    auto const move = [&](scav_rect &rect) {
      if ((rect.x == 0) && (rect.y == 0) && (rect.w == 0) && (rect.h == 0)) { return; }
      int32_t &lo{ y ? rect.y : rect.x };
      int32_t &len{ y ? rect.h : rect.w };
      int32_t const hi{ shifted(lo + len, cut, by) };
      lo = shifted(lo, cut, by);
      len = hi - lo;
    };
    auto const move_point = [&](int32_t &px, int32_t &py) {
      if (!chart && !inside_closed(box, { .x = px, .y = py })) { return; }
      int32_t &v{ y ? py : px };
      v = shifted(v, cut, by);
    };
    for (uint32_t st = 0; st < c.states.size(); ++st) {
      if ((c.states[st].live == 0) || (!chart && !within(st, owner))) { continue; }
      move(z.state[st]);
      for (PodVector<scav_rect> *band :
           { &z.before, &z.after, &z.lead, &z.trail, &z.loop }) {
        if (st < band->size()) { move((*band)[st]); }
      }
    }
    for (uint32_t m = 0; m < c.submachines.size(); ++m) {
      uint32_t const up{ c.submachines[m].owner.v };
      bool const inner{ chart || ((up != INVALID) && within(up, owner)) };
      if ((c.submachines[m].live == 0) || !inner) { continue; }
      move(z.sub[m]);
      Span const nodes{ o.sub_nodes[m] };
      for (uint32_t k = 0; k < nodes.len; ++k) {
        scav_point &at{ z.node[nodes.off + k] };
        int32_t &v{ y ? at.y : at.x };
        v = shifted(v, cut, by);
      }
    }
    for (scav_point &at : r.points) { move_point(at.x, at.y); }
    for (scav_port_slot &slot : r.slots) { move_point(slot.x, slot.y); }
    if (chart) {
      move(z.chart);
    } else if (owner < z.natural.size()) {
      int32_t &len{ y ? z.natural[owner].h : z.natural[owner].w };
      len -= by;
    }
    for (Item &item : sc.items) {
      item.lo = shifted(item.lo, cut, by);
      item.hi = shifted(item.hi, cut, by);
    }
  }

  // Closes up to `budget` of the free room in `range` along `y` inside `owner`, cutting
  // region `frame`: each free gap its share in proportion to its width, far gaps first.
  int32_t close(uint32_t owner,
                uint32_t frame,
                bool y,
                Extent range,
                int32_t budget,
                Pivot const &pivot,
                LaneLimit &why) {
    why = LaneLimit::Room;
    if ((frame < z.folded.size()) && (z.folded[frame] != 0)) {
      why = LaneLimit::Folded;
      return 0;
    }
    gather(owner, frame, y, pivot);
    Extent const sub{ extent_of(z.sub[frame], y) };
    int32_t const lo{ imax(range.lo, sub.lo) };
    int32_t const hi{ imin(range.hi, sub.hi) };
    sc.free.clear();
    int32_t cursor{ lo };
    for (Extent const &e : sc.blocked) {
      if (e.lo >= hi) { break; }
      if (e.hi <= cursor) { continue; }
      if (e.lo > cursor) { sc.free.push_back({ .lo = cursor, .hi = e.lo }); }
      cursor = imax(cursor, e.hi);
    }
    if (cursor < hi) { sc.free.push_back({ .lo = cursor, .hi = hi }); }
    Wide width{ 0 };
    for (Extent const &e : sc.free) { width += Wide{ e.hi } - e.lo; }
    Wide const total{ imin(Wide{ budget }, width) };
    if (total < budget) { why = LaneLimit::Full; }
    if (total <= 0) { return 0; }
    int32_t closed{ 0 };
    for (size_t k = sc.free.size(); k-- > 0;) {
      Extent const gap{ sc.free[k] };
      auto const share{ static_cast<int32_t>((total * (Wide{ gap.hi } - gap.lo)) /
                                             width) };
      if (share <= 0) { continue; }
      LaneLimit held{ LaneLimit::Room };
      int32_t const by{ limit(owner, y, pivot, gap.lo, gap.hi, share, held) };
      if (by < share) { why = held; }
      if (by <= 0) { continue; }
      shift(owner, y, gap.hi, by);
      closed += by;
    }
    return closed;
  }
};

}  // namespace

void reclaim_lanes(Chart const &c,
                   SubmachineOrders const &o,
                   scav_spaces const &s,
                   scav_profile const &p,
                   SizedLayout &z,
                   Routes &r) {
  if (p.lane_reclaim == 0) { return; }
  Reclaim x{ .c = c, .o = o, .s = s, .p = p, .z = z, .r = r, .sc = scratch() };
  bool const traced{ trace_sink() != nullptr };
  for (LaneRoom const &room : z.lanes) {
    Extent const gap{ gap_of(z, room) };
    uint32_t const lanes{ traced ? lanes_in(c, o, z, r, room.frame, gap, x.sc.at) : 0U };
    bool const y{ room.down != 0 };
    uint32_t const owner{ c.submachines[room.frame].owner.v };
    LaneLimit why{ LaneLimit::Room };
    Extent const was{ extent_of(x.owner_box(owner), y) };
    int32_t const closed{ x.close(
        owner,
        room.frame,
        y,
        gap,
        room.room,
        { .node = room.anchor, .rank = room.boundary, .along = true },
        why) };

    // Each owner up the chain closes what the one inside it gave up.
    int32_t carried{ closed };
    Extent far{ .lo = was.hi - closed, .hi = was.hi };
    for (uint32_t child{ owner }; (carried > 0) && (child != INVALID);) {
      uint32_t const frame{ c.states[child].parent.v };
      uint32_t const up{ c.submachines[frame].owner.v };
      uint32_t const node{ o.state_node[child] };
      Extent const before{ extent_of(x.owner_box(up), y) };
      LaneLimit ignored{ LaneLimit::Room };
      carried = x.close(
          up,
          frame,
          y,
          far,
          carried,
          { .node = node, .rank = o.nodes[node].rank, .along = runs_down(o, frame) == y },
          ignored);
      far = { .lo = before.hi - carried, .hi = before.hi };
      child = up;
    }

    if (traced) {
      trace_emit({ .kind = TraceKind::LanesRouted,
                   .pass = static_cast<uint16_t>(why),
                   .frame = room.frame,
                   .lanes = { .boundary = room.boundary,
                              .lanes = lanes,
                              .room = room.room,
                              .lo = gap.lo,
                              .hi = gap.hi,
                              .closed = closed } });
    }
  }
}

}  // namespace scav
