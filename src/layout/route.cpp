// A transition's polyline is its segments' nets end to end: one net per segment,
// routed in that segment's frame, with a port slot at every border it crosses.

#include "layout/route.h"

#include "layout/nudge.h"

#include "layout/decompose.h"
#include "layout/geom.h"
#include "layout/label.h"
#include "layout/order.h"
#include "layout/router.h"
#include "layout/shard.h"
#include "layout/size.h"
#include "layout/trace.h"
#include "scav/scav_core.h"
#include "scav/scav_layout.h"
#include "scav_cold.h"
#include "scav_int.h"
#include "scav_pod_vector.h"
#include "scav_shard.h"
#include "scav_stable_sort.h"
#include "scav_thread.h"
#include "scav_vec.h"

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>
#include <vector>

namespace scav {

Routes::Routes(Routes &&) noexcept = default;
Routes &Routes::operator=(Routes &&) noexcept = default;
Routes::~Routes() = default;
static_assert(std::is_nothrow_move_constructible_v<Routes> &&
              std::is_nothrow_move_assignable_v<Routes>);

namespace {

// Moves an inner-face end on `frame`'s edge square out to the owner's border; to the gap's
// midpoint where another region is in the way; unmoved where the leg crosses a wall.
scav_point on_owner_border(Chart const &c,
                           SizedLayout const &z,
                           uint32_t frame,
                           scav_point at) {
  if (frame >= c.submachines.size()) { return at; }
  uint32_t const owner{ c.submachines[frame].owner.v };
  if (owner >= z.state.size()) { return at; }
  scav_rect const &f{ z.sub[frame] };
  scav_rect const &b{ z.state[owner] };
  scav_point out{ at };
  bool const along_x{ (at.x == f.x) || (at.x == (f.x + f.w)) };
  if (at.x == f.x) {
    out.x = b.x;
  } else if (at.x == (f.x + f.w)) {
    out.x = b.x + b.w;
  } else if (at.y == f.y) {
    out.y = b.y;
  } else if (at.y == (f.y + f.h)) {
    out.y = b.y + b.h;
  } else {
    return at;
  }
  scav_rect const leg{ span_rect(at, out) };
  int32_t const from{ along_x ? at.x : at.y };
  int32_t const to{ along_x ? out.x : out.y };
  int32_t near{ to };  // the nearest other region's edge the leg meets, else `to`
  Span const subs{ c.states[owner].submachines };
  for (uint32_t k = 0; k < subs.len; ++k) {
    uint32_t const m{ c.submachine_ids[subs.off + k].v };
    if ((m == frame) || (c.submachines[m].live == 0) || !overlaps(leg, z.sub[m])) {
      continue;
    }
    scav_rect const &r{ z.sub[m] };
    int32_t const lo{ along_x ? r.x : r.y };
    near = (to < from) ? imax(near, lo + (along_x ? r.w : r.h)) : imin(near, lo);
  }
  if (near != to) {
    int32_t const sep{ imin(from, near) +
                       floor_div(imax(from, near) - imin(from, near), 2) };
    return along_x ? scav_point{ .x = sep, .y = at.y } : scav_point{ .x = at.x, .y = sep };
  }
  for (scav_rect const &wall : state_walls(z, owner)) {
    if ((wall.w > 0) && (wall.h > 0) && overlaps(leg, wall)) { return at; }
  }
  return out;
}

scav_point centre(scav_rect const &r) {
  return { .x = r.x + floor_div(r.w, 2), .y = r.y + floor_div(r.h, 2) };
}

// The gap between two live sibling regions that no third region enters: `low` lies left
// of or above it and `high` right of or below it, `line` is the divider down its middle,
// and `rect` runs between their facing edges along the span both share.
struct Gap {
  uint32_t low, high;  // -> submachines
  bool vertical;       // the two regions sit side by side
  int32_t line;
  scav_rect rect;
};

// Appends the gaps between each live state's live regions.
void region_gaps(Chart const &c, SizedLayout const &z, PodVector<Gap> &out) {
  out.clear();
  for (uint32_t st = 0; st < c.states.size(); ++st) {
    Span const subs{ c.states[st].submachines };
    if ((c.states[st].live == 0) || (subs.len < 2)) { continue; }
    for (uint32_t i = 0; i < subs.len; ++i) {
      for (uint32_t j = i + 1; j < subs.len; ++j) {
        uint32_t a{ c.submachine_ids[subs.off + i].v };
        uint32_t b{ c.submachine_ids[subs.off + j].v };
        if ((c.submachines[a].live == 0) || (c.submachines[b].live == 0)) { continue; }
        bool const vertical{ ((z.sub[a].x + z.sub[a].w) <= z.sub[b].x) ||
                             ((z.sub[b].x + z.sub[b].w) <= z.sub[a].x) };
        if (vertical ? (z.sub[b].x < z.sub[a].x) : (z.sub[b].y < z.sub[a].y)) {
          std::swap(a, b);
        }
        scav_rect const &lo{ z.sub[a] };
        scav_rect const &hi{ z.sub[b] };
        scav_rect const shared{ intersection(lo, hi) };
        scav_rect const gap{ vertical ? scav_rect{ .x = lo.x + lo.w,
                                                   .y = shared.y,
                                                   .w = hi.x - (lo.x + lo.w),
                                                   .h = shared.h }
                                      : scav_rect{ .x = shared.x,
                                                   .y = lo.y + lo.h,
                                                   .w = shared.w,
                                                   .h = hi.y - (lo.y + lo.h) } };
        if ((gap.w <= 0) || (gap.h <= 0)) { continue; }
        bool clear{ true };
        for (uint32_t k = 0; k < subs.len; ++k) {
          uint32_t const m{ c.submachine_ids[subs.off + k].v };
          clear = clear && ((m == a) || (m == b) || (c.submachines[m].live == 0) ||
                            !overlaps(gap, z.sub[m]));
        }
        if (!clear) { continue; }
        int32_t const line{ vertical ? (gap.x + floor_div(gap.w, 2))
                                     : (gap.y + floor_div(gap.h, 2)) };
        out.push_back(
            { .low = a, .high = b, .vertical = vertical, .line = line, .rect = gap });
      }
    }
  }
}

// The coordinate of region `m`'s face on `gap`.
int32_t gap_face(Gap const &gap, uint32_t m) {
  bool const low{ gap.low == m };
  if (gap.vertical) { return low ? gap.rect.x : (gap.rect.x + gap.rect.w); }
  return low ? gap.rect.y : (gap.rect.y + gap.rect.h);
}

// The gap beside region `frame` that `end` lies in, off `frame`'s face; INVALID where none
// is.
uint32_t gap_of(PodVector<Gap> const &gaps, uint32_t frame, scav_point end) {
  for (uint32_t i = 0; i < gaps.size(); ++i) {
    Gap const &gap{ gaps[i] };
    if (((gap.low == frame) || (gap.high == frame)) && (end.x >= gap.rect.x) &&
        (end.x <= (gap.rect.x + gap.rect.w)) && (end.y >= gap.rect.y) &&
        (end.y <= (gap.rect.y + gap.rect.h)) &&
        ((gap.vertical ? end.x : end.y) != gap_face(gap, frame))) {
      return i;
    }
  }
  return INVALID;
}

// True when `end` lies in a gap beside region `frame`; `stub` is then `end` moved square
// into `frame`, `band` past the divider or onto the face where that is farther, and onto
// the face where a state of `frame` comes within `bumper` of that.
bool gap_stub(Chart const &c,
              SizedLayout const &z,
              PodVector<Gap> const &gaps,
              int32_t band,
              int32_t bumper,
              uint32_t frame,
              scav_point end,
              scav_point &stub) {
  uint32_t const at{ gap_of(gaps, frame, end) };
  if (at == INVALID) { return false; }
  Gap const &gap{ gaps[at] };
  int32_t const face{ gap_face(gap, frame) };
  stub = end;
  int32_t &across{ gap.vertical ? stub.x : stub.y };
  across = (gap.low == frame) ? imin(face, gap.line - band) : imax(face, gap.line + band);
  Span const kids{ c.submachines[frame].children };
  for (uint32_t k = 0; k < kids.len; ++k) {
    uint32_t const st{ c.state_ids[kids.off + k].v };
    if ((c.states[st].live != 0) &&
        overlaps(span_rect(end, stub), grow(z.state[st], bumper))) {
      across = face;
      break;
    }
  }
  return !same(stub, end);
}

// The gap a route from region `from` to region `to` crosses: the one between them, else
// the first beside `from` on the side facing `to`; INVALID where none is.
uint32_t gap_toward(PodVector<Gap> const &gaps,
                    SizedLayout const &z,
                    uint32_t from,
                    uint32_t to) {
  scav_rect const &a{ z.sub[from] };
  scav_rect const &b{ z.sub[to] };
  uint32_t facing{ INVALID };
  for (uint32_t i = 0; i < gaps.size(); ++i) {
    Gap const &gap{ gaps[i] };
    if (((gap.low == from) && (gap.high == to)) ||
        ((gap.low == to) && (gap.high == from))) {
      return i;
    }
    bool const toward_low{ gap.vertical ? ((b.x + b.w) <= a.x) : ((b.y + b.h) <= a.y) };
    bool const toward_high{ gap.vertical ? (b.x >= (a.x + a.w)) : (b.y >= (a.y + a.h)) };
    if ((facing == INVALID) &&
        ((toward_high && (gap.low == from)) || (toward_low && (gap.high == from)))) {
      facing = i;
    }
  }
  return facing;
}

// A point placed on a divider.
struct OnDivider {
  bool vertical;
  int32_t line, along;
};

// The room an end on a divider keeps.
struct DividerRoom {
  int32_t clear;  // inside the gap's ends, and inside the face of a state it meets level
  int32_t pitch;  // from the divider's other ends where it holds them, else `clear`
  int32_t band;  // either side of the divider, the reach in which states are kept clear of
  int32_t bumper;  // from each state within `band` of the divider or across the gap
};

// A side of a divider an end's route runs on: the region there, and the state the route
// meets next on it; INVALID for none.
struct DividerSide {
  uint32_t region{ INVALID };
  uint32_t meets{ INVALID };
};

// The coordinate along `gap`'s divider for a new end: the first of `want` with its room on
// `sides`, else the one with that room nearest `want[0]`, else `want[0]` held inside the
// gap; appended to `taken`. `blocks` is scratch.
SCAV_COLD int32_t on_divider(Chart const &c,
                             SizedLayout const &z,
                             Gap const &gap,
                             std::array<int32_t, 3> const &want,
                             uint32_t wanted,
                             std::array<DividerSide, 2> const &sides,
                             DividerRoom const &room,
                             PodVector<OnDivider> &taken,
                             PodVector<std::array<int32_t, 2>> &blocks) {
  int32_t const lo{ gap.vertical ? gap.rect.y : gap.rect.x };
  int32_t const len{ gap.vertical ? gap.rect.h : gap.rect.w };
  int32_t const inset{ imin(room.clear, len / 2) };
  int32_t const first{ lo + inset };
  int32_t const last{ (lo + len) - inset };
  blocks.clear();                                  // open intervals along the divider
  std::array<std::array<int32_t, 2>, 4> beside{};  // off the face of a met state in reach
  uint32_t besides{ 0 };
  for (DividerSide const &side : sides) {
    if (side.region >= c.submachines.size()) { continue; }
    bool const low{ side.region == gap.low };
    int32_t const face{ gap_face(gap, side.region) };
    int32_t const near{ low ? imin(face, gap.line - room.band) : gap.line };
    int32_t const far{ low ? gap.line : imax(face, gap.line + room.band) };
    Span const kids{ c.submachines[side.region].children };
    for (uint32_t k = 0; k < kids.len; ++k) {
      uint32_t const st{ c.state_ids[kids.off + k].v };
      if (c.states[st].live == 0) { continue; }
      scav_rect const r{ grow(z.state[st], room.bumper) };
      int32_t const across{ gap.vertical ? r.x : r.y };
      if ((across >= far) || ((across + (gap.vertical ? r.w : r.h)) <= near)) { continue; }
      int32_t const along{ gap.vertical ? r.y : r.x };
      int32_t const extent{ gap.vertical ? r.h : r.w };
      if (st != side.meets) {
        blocks.push_back({ along, along + extent });
        continue;
      }
      int32_t const in{ imin(room.clear, (extent / 2) - room.bumper) };
      beside[besides++] = { COORD_MIN, along + room.bumper + in };
      beside[besides++] = { (along + extent) - room.bumper - in, COORD_MAX };
    }
  }
  size_t const loose{ blocks.size() };
  for (uint32_t k = 0; k < besides; ++k) { blocks.push_back(beside[k]); }
  auto const held = [&](int32_t v) { return imin(imax(v, first), last); };
  int32_t const base{ held(want[0]) };
  int32_t at{ base };
  bool found{ false };
  // True for an end on this divider.
  auto const ours = [&gap](OnDivider const &had) {
    return (had.vertical == gap.vertical) && (had.line == gap.line);
  };
  // Every block, then without the met states' faces where those leave no room; each with
  // the other ends `pitch` apart, then `clear`.
  for (size_t const limit : { blocks.size(), loose }) {
    for (int32_t const apart : { room.pitch, room.clear }) {
      auto const roomy = [&](int32_t v) {
        if ((v < first) || (v > last)) { return false; }
        for (size_t k = 0; k < limit; ++k) {
          if ((v > blocks[k][0]) && (v < blocks[k][1])) { return false; }
        }
        for (OnDivider const &had : taken) {
          if (ours(had) && (v > (had.along - apart)) && (v < (had.along + apart))) {
            return false;
          }
        }
        return true;
      };
      for (uint32_t k = 0; !found && (k < imin(wanted, 3U)); ++k) {
        found = roomy(held(want[k]));
        if (found) { at = held(want[k]); }
      }
      Wide nearest{ -1 };
      auto const consider = [&](int32_t v) {
        Wide const off{ (v > base) ? (Wide{ v } - base) : (Wide{ base } - v) };
        if (roomy(v) && ((nearest < 0) || (off < nearest))) {
          nearest = off;
          at = v;
        }
      };
      if (!found) {
        consider(first);
        consider(last);
        for (size_t k = 0; k < limit; ++k) {
          consider(blocks[k][0]);
          consider(blocks[k][1]);
        }
        for (OnDivider const &had : taken) {
          if (!ours(had)) { continue; }
          consider(had.along - apart);
          consider(had.along + apart);
        }
      }
      found = found || (nearest >= 0);
      if (found) { break; }
    }
    if (found) { break; }
  }
  taken.push_back({ .vertical = gap.vertical, .line = gap.line, .along = at });
  return at;
}

// One segment's routing problem, before it is grouped into its frame's batch.
struct Planned {
  uint32_t frame;
  scav_point src, dst;
  uint32_t src_state, dst_state;  // -> states, INVALID unless the end is a box centre
  uint32_t seg;                   // -> SplitGraph::segments, for its bend chain
  int32_t loop;                   // `RouteNet::loop`
  uint32_t loop_state;            // -> states, the box a loop runs off; INVALID for none
  uint32_t src_stubbed, dst_stubbed;  // `RouteNet`'s stubs
  scav_point src_stub, dst_stub;
};

// Slides each state-border slot along its face level with the point across it on its outer
// side: the next end for a slot the route leaves by, the previous end for one it enters
// by. A slot stays where that end is a box, or where the spot is off the face's free span.
void slide_slots(Chart const &c,
                 SplitGraph const &g,
                 SizedLayout const &z,
                 scav_profile const &p,
                 std::vector<PodVector<uint32_t>> const &seg_bends,
                 PodVector<Span> const &trans_nets,
                 PodVector<scav_span> const &trans_slots,
                 PodVector<uint32_t> const &slot_port,
                 std::vector<OccupiedSpan> const &occupied,  // keyed by state
                 PodVector<scav_port_slot> &slots,
                 PodVector<Planned> &planned) {
  int32_t const clear{ route_clearance(p) };
  int32_t const bumper{ box_clearance(p) };
  auto const state_of = [&](uint32_t i) { return g.ports[slot_port[i]].state.v; };
  auto const along = [&](uint32_t i) {
    return (slots[i].side < 2) ? slots[i].y : slots[i].x;
  };
  auto const face_coord = [](scav_rect const &b, uint32_t side) {
    switch (side) {
      case 0: return b.x;
      case 1: return b.x + b.w;
      case 2: return b.y;
      default: return b.y + b.h;
    }
  };
  auto const on_face = [&](uint32_t i) {
    uint32_t const st{ state_of(i) };
    if (st >= z.state.size()) { return false; }
    return ((slots[i].side < 2) ? slots[i].x : slots[i].y) ==
           face_coord(z.state[st], slots[i].side);
  };
  // True when `v` along slot `i`'s face is `clear` inside the dividers between region `m`,
  // its inner frame, and the state's other live regions; true for a frame the state does
  // not own.
  auto const in_region = [&](uint32_t i, uint32_t m, int32_t v) {
    uint32_t const st{ state_of(i) };
    if ((m >= c.submachines.size()) || (c.submachines[m].owner.v != st)) { return true; }
    bool const y_axis{ slots[i].side < 2 };
    scav_rect const &r{ z.sub[m] };
    int32_t const r_lo{ y_axis ? r.y : r.x };
    int32_t const r_hi{ r_lo + (y_axis ? r.h : r.w) };
    Span const subs{ c.states[st].submachines };
    for (uint32_t k = 0; k < subs.len; ++k) {
      uint32_t const o{ c.submachine_ids[subs.off + k].v };
      if ((o == m) || (o >= c.submachines.size()) || (c.submachines[o].live == 0)) {
        continue;
      }
      scav_rect const &q{ z.sub[o] };
      int32_t const q_lo{ y_axis ? q.y : q.x };
      int32_t const q_hi{ q_lo + (y_axis ? q.h : q.w) };
      if ((q_hi <= r_lo) && (v < (q_hi + floor_div(r_lo - q_hi, 2) + clear))) {
        return false;
      }
      if ((q_lo >= r_hi) && (v > ((r_hi + floor_div(q_lo - r_hi, 2)) - clear))) {
        return false;
      }
    }
    return true;
  };
  // True when `v` along slot `i`'s face is `border_band` inside its corners, off its
  // occupied spans, `bumper` off the bands lining the face, inside its inner frame `m`'s
  // share of the face, and more than `clear` short of its neighbour slots.
  auto const free_at = [&](uint32_t i, uint32_t m, int32_t v) {
    if (!in_region(i, m, v)) { return false; }
    uint32_t const side{ slots[i].side };
    uint32_t const st{ state_of(i) };
    scav_rect const &box{ z.state[st] };
    bool const y_axis{ side < 2 };
    int32_t const pad{ z.before[st].x - box.x };
    int32_t const lo{ y_axis ? box.y : box.x };
    int32_t const len{ y_axis ? box.h : box.w };
    int32_t const inset{ imin(border_band(p), len / 2) };
    if ((v < (lo + inset)) || (v > ((lo + len) - inset))) { return false; }
    if (occupied_at(occupied, st, side, v)) { return false; }
    int32_t const face{ face_coord(box, side) };
    for (scav_rect const &wall : state_walls(z, st)) {
      if ((wall.w <= 0) || (wall.h <= 0)) { continue; }
      int32_t const w_lo{ y_axis ? wall.y : wall.x };
      int32_t const w_hi{ w_lo + (y_axis ? wall.h : wall.w) };
      int32_t const a_lo{ y_axis ? wall.x : wall.y };
      int32_t const a_hi{ a_lo + (y_axis ? wall.w : wall.h) };
      bool const lines{ (face >= (a_lo - pad - bumper)) &&
                        (face <= (a_hi + pad + bumper)) };
      if (lines && (v >= (w_lo - bumper)) && (v <= (w_hi + bumper))) { return false; }
    }
    int32_t const now{ along(i) };
    for (uint32_t j = 0; j < slots.size(); ++j) {
      if ((j == i) || (slots[j].side != side) || (state_of(j) != st) || !on_face(j)) {
        continue;
      }
      int32_t const other{ along(j) };
      if ((other == now) ||
          ((other < now) ? (v <= (other + clear)) : (v >= (other - clear)))) {
        return false;
      }
    }
    return true;
  };
  // Slides slot `i`, its transition's `k`th, level with the point on the net beside it.
  auto const slide = [&](Span nets, uint32_t i, uint32_t k, bool next) {
    Planned const &pn{ planned[nets.off + k + (next ? 1U : 0U)] };
    uint32_t const inner{ planned[nets.off + k + (next ? 0U : 1U)].frame };
    PodVector<uint32_t> const &bends{ seg_bends[pn.seg] };
    if (bends.empty() && ((next ? pn.dst_state : pn.src_state) != INVALID)) { return; }
    scav_point to{ next ? pn.dst : pn.src };
    if (!bends.empty()) { to = z.node[next ? bends.front() : bends.back()]; }
    int32_t const v{ (slots[i].side < 2) ? to.y : to.x };
    if ((v == along(i)) || !free_at(i, inner, v)) { return; }
    ((slots[i].side < 2) ? slots[i].y : slots[i].x) = v;
    scav_point const at{ .x = slots[i].x, .y = slots[i].y };
    planned[nets.off + k].dst = at;
    planned[nets.off + k + 1].src = at;
  };
  for (uint32_t t = 0; t < trans_slots.size(); ++t) {
    scav_span const ss{ trans_slots[t] };
    Span const nets{ trans_nets[t] };
    if ((ss.len == 0) || (nets.len != (ss.len + 1))) { continue; }
    // True when slot `k`'s state encloses the frame of the net before it.
    auto const leaves = [&](uint32_t k) {
      uint32_t const frame{ g.segments[planned[nets.off + k].seg].frame.v };
      StateId const owner{ (frame < c.submachines.size()) ? c.submachines[frame].owner
                                                          : StateId{ INVALID } };
      return (owner.v != INVALID) &&
             ancestor_or_self(c, StateId{ state_of(ss.off + k) }, owner);
    };
    auto const movable = [&](uint32_t k) {
      return (state_of(ss.off + k) != INVALID) && on_face(ss.off + k);
    };
    for (uint32_t k = ss.len; k-- > 0;) {  // exits, outermost first
      if (movable(k) && leaves(k)) { slide(nets, ss.off + k, k, true); }
    }
    for (uint32_t k = 0; k < ss.len; ++k) {  // entries, outermost first
      if (movable(k) && !leaves(k)) { slide(nets, ss.off + k, k, false); }
    }
  }
}

// `reseat_slots` for transition `t`.
void reseat_trans_slots(SplitGraph const &g,
                        SizedLayout const &z,
                        uint32_t t,
                        Routes &out) {
  if ((t >= out.route.size()) || (t >= g.trans_segments.size())) { return; }
  scav_span const ports{ out.port[t] };
  scav_span const route{ out.route[t] };
  Span const segs{ g.trans_segments[t] };
  if ((ports.len == 0) || (route.len < 2) || (ports.len >= segs.len)) { return; }
  uint32_t from{ 0 };  // the route segment the slot before lies on
  for (uint32_t k = 0; k < ports.len; ++k) {
    scav_port_slot &slot{ out.slots[ports.off + k] };
    uint32_t const port{ g.segments[segs.off + k].dst_port };
    if (port >= g.ports.size()) { continue; }
    SplitPort const &pt{ g.ports[port] };
    scav_rect box{ (pt.state.v != INVALID) ? z.state[pt.state.v] : z.sub[pt.sub.v] };
    if (pt.into.v != INVALID) {  // a divider port's box: its line, across both regions
      scav_rect const &other{ z.sub[pt.into.v] };
      bool const upright{ slot.side < 2 };
      int32_t const lo{ upright ? imin(box.y, other.y) : imin(box.x, other.x) };
      int32_t const hi{ upright ? imax(box.y + box.h, other.y + other.h)
                                : imax(box.x + box.w, other.x + other.w) };
      box = upright ? scav_rect{ .x = slot.x, .y = lo, .w = 0, .h = hi - lo }
                    : scav_rect{ .x = lo, .y = slot.y, .w = hi - lo, .h = 0 };
    }
    // Where segment `i` meets `face` inside its span, nearest the slot along it.
    auto const meet = [&](uint32_t face, uint32_t i, scav_point &at) {
      scav_point const a{ out.points[route.off + i] };
      scav_point const b{ out.points[route.off + i + 1] };
      bool const upright{ face < 2 };  // the face runs down the page
      int32_t line{ box.y + box.h };
      switch (face) {
        case 0: line = box.x; break;
        case 1: line = box.x + box.w; break;
        case 2: line = box.y; break;
        default: break;
      }
      int32_t const lo{ upright ? box.y : box.x };
      int32_t const hi{ lo + (upright ? box.h : box.w) };
      int32_t const a_across{ upright ? a.x : a.y };
      int32_t const b_across{ upright ? b.x : b.y };
      int32_t const a_along{ upright ? a.y : a.x };
      int32_t const b_along{ upright ? b.y : b.x };
      if ((imin(a_across, b_across) > line) || (imax(a_across, b_across) < line) ||
          ((a_across != b_across) && (a_along != b_along))) {
        return false;
      }
      int32_t const was{ upright ? slot.y : slot.x };
      int32_t const along{ (a_across == b_across) ? imin(imax(was, imin(a_along, b_along)),
                                                         imax(a_along, b_along))
                                                  : a_along };
      if ((along < lo) || (along > hi)) { return false; }
      at = upright ? scav_point{ .x = line, .y = along }
                   : scav_point{ .x = along, .y = line };
      return true;
    };
    bool placed{ false };
    for (uint32_t i = from; !placed && ((i + 1) < route.len); ++i) {
      scav_point const a{ out.points[route.off + i] };
      scav_point const b{ out.points[route.off + i + 1] };
      placed = (slot.x >= imin(a.x, b.x)) && (slot.x <= imax(a.x, b.x)) &&
               (slot.y >= imin(a.y, b.y)) && (slot.y <= imax(a.y, b.y));
      if (placed) { from = i; }
    }
    for (uint32_t pass = 0; !placed && (pass < 2); ++pass) {
      for (uint32_t i = from; !placed && ((i + 1) < route.len); ++i) {
        for (uint32_t face = 0; !placed && (face < 4); ++face) {
          scav_point at{};
          if (((pass == 0) != (face == slot.side)) || !meet(face, i, at)) { continue; }
          slot.x = at.x;
          slot.y = at.y;
          slot.side = face;
          from = i;
          placed = true;
        }
      }
    }
  }
}

// True when `b` and `frame` are `a`'s input and frame with every coordinate moved by one
// delta, written to `dx`/`dy`; compares every input the router and the nudger read.
bool same_but_shifted(RouteFrameCache const &a,
                      RouteInput const &b,
                      scav_rect const &frame,
                      int32_t &dx,
                      int32_t &dy) {
  RouteInput const &x{ a.in };
  if ((x.obstacles.size() != b.obstacles.size()) || (x.nets.size() != b.nets.size()) ||
      (x.waypoints.size() != b.waypoints.size()) || (x.inscribed != b.inscribed) ||
      (x.corner != b.corner) || (x.first_wall != b.first_wall)) {
    return false;
  }
  if ((x.region.w != b.region.w) || (x.region.h != b.region.h)) { return false; }
  if ((x.enclosure.w != b.enclosure.w) || (x.enclosure.h != b.enclosure.h) ||
      ((b.enclosure.x - x.enclosure.x) != (b.region.x - x.region.x)) ||
      ((b.enclosure.y - x.enclosure.y) != (b.region.y - x.region.y))) {
    return false;
  }
  if (std::memcmp(&x.profile, &b.profile, sizeof(scav_profile)) != 0) { return false; }
  if (x.occupied.size() != b.occupied.size()) { return false; }
  dx = b.region.x - x.region.x;
  dy = b.region.y - x.region.y;
  for (uint32_t i = 0; i < x.occupied.size(); ++i) {
    OccupiedSpan const &p{ x.occupied[i] };
    OccupiedSpan const &q{ b.occupied[i] };
    if ((p.obstacle != q.obstacle) || (p.face != q.face) || (p.len != q.len) ||
        ((q.lo - p.lo) != ((p.face < 2) ? dy : dx))) {
      return false;
    }
  }
  auto const moved_pt = [dx, dy](scav_point const &p, scav_point const &q) {
    return ((q.x - p.x) == dx) && ((q.y - p.y) == dy);
  };
  auto const moved_rect = [&](scav_rect const &p, scav_rect const &q) {
    return (p.w == q.w) && (p.h == q.h) && ((q.x - p.x) == dx) && ((q.y - p.y) == dy);
  };
  if (!moved_rect(a.frame, frame) || (x.gaps.size() != b.gaps.size())) { return false; }
  for (uint32_t i = 0; i < x.gaps.size(); ++i) {
    if (!moved_rect(x.gaps[i], b.gaps[i])) { return false; }
  }
  for (uint32_t i = 0; i < x.obstacles.size(); ++i) {
    if (!moved_rect(x.obstacles[i], b.obstacles[i])) { return false; }
  }
  for (uint32_t i = 0; i < x.waypoints.size(); ++i) {
    if (!moved_pt(x.waypoints[i], b.waypoints[i])) { return false; }
  }
  for (uint32_t i = 0; i < x.nets.size(); ++i) {
    RouteNet const &p{ x.nets[i] };
    RouteNet const &q{ b.nets[i] };
    if ((p.src_obstacle != q.src_obstacle) || (p.dst_obstacle != q.dst_obstacle) ||
        (p.waypoint_off != q.waypoint_off) || (p.waypoint_len != q.waypoint_len) ||
        (p.src_face != q.src_face) || (p.dst_face != q.dst_face) || (p.lean != q.lean) ||
        (p.loop != q.loop) || (p.src_clear != q.src_clear) ||
        (p.dst_clear != q.dst_clear) || (p.apart != q.apart) ||
        (p.loop_box != q.loop_box) || !moved_pt(p.src, q.src) || !moved_pt(p.dst, q.dst) ||
        (p.src_stubbed != q.src_stubbed) || (p.dst_stubbed != q.dst_stubbed) ||
        ((p.src_stubbed != 0) && !moved_pt(p.src_stub, q.src_stub)) ||
        ((p.dst_stubbed != 0) && !moved_pt(p.dst_stub, q.dst_stub))) {
      return false;
    }
  }
  return true;
}

// One frame's routes, written by the shard that owns the frame, read back in frame order.
struct FrameRoutes {
  PodVector<scav_point> points;
  PodVector<scav_span> net_points;  // -> points, parallel to the frame's nets
  PodVector<RouteMetrics> metrics;  // parallel to the frame's nets
};

// Adds the turns of `fr`'s nets, planned as `nets` into `planned`, to `turned`, and moves
// `sum`, the larger of each transition's `least` and its turns, summed.
void count_turns(FrameRoutes const &fr,
                 PodVector<uint32_t> const &nets,
                 PodVector<Planned> const &planned,
                 SplitGraph const &g,
                 PodVector<int32_t> const &least,
                 PodVector<int32_t> &turned,
                 int64_t &sum) {
  for (uint32_t j = 0; (j < nets.size()) && (j < fr.net_points.size()); ++j) {
    uint32_t const t{ g.segments[planned[nets[j]].seg].trans.v };
    scav_span const at{ fr.net_points[j] };
    int32_t turns{ 0 };
    for (uint32_t k = 0; (k + 2) < at.len; ++k) {
      scav_point const *q{ fr.points.data() + at.off + k };
      turns += (direction(q[0], q[1]) != direction(q[1], q[2])) ? 1 : 0;
    }
    int32_t const floor{ (t < least.size()) ? least[t] : 0 };
    sum -= imax(floor, turned[t]);
    turned[t] += turns;
    sum += imax(floor, turned[t]);
  }
}

// Per-thread, reused across the frames the thread routes; one shard uses it at a time.
struct FrameScratch {
  RouteInput in;
  RouteOutput ro;
  PodVector<uint32_t> obstacle_index;  // -> in.obstacles; INVALID off this frame
  PodVector<uint32_t> obstacle_states;
  PodVector<scav_rect> own;
  PodVector<scav_path_clear> keep;  // parallel to `in.nets`: each net's end clears
  PodVector<uint8_t> in_chain;      // parallel to states; 1 on the frame owner's chain
  PodVector<uint32_t> chain;        // -> states, the owner and its enclosing states
  PodVector<scav_rect> walls;       // what the nudger keeps the frame's lanes out of
  PodVector<uint64_t> pick;         // one bit per state, the gather's candidates
};

FrameScratch &frame_scratch() {
  thread_local FrameScratch s;
  return s;
}

// Every buffer one call holds across its `parallel_for`, reassigned in place.
struct CallScratch {
  CallScratch() = default;
  CallScratch(CallScratch const &) = default;
  CallScratch &operator=(CallScratch const &) = default;
  SCAV_NOINLINE CallScratch(CallScratch &&) noexcept;
  SCAV_NOINLINE CallScratch &operator=(CallScratch &&) noexcept;
  SCAV_NOINLINE ~CallScratch();

  std::array<PodVector<uint32_t>, 2> faces;
  PodVector<uint32_t> port_seg, seg_reversed;
  std::vector<PodVector<uint32_t>> seg_bends;
  PodVector<uint32_t> slot_port;  // parallel to `Routes::slots`: each slot's port
  PodVector<Planned> planned;
  PodVector<Span> trans_nets;
  PodVector<scav_extent> loop_label;
  PodVector<scav_rect> loop_row;
  PodVector<scav_point> loop_points;
  PodVector<scav_span> loop_span;      // per transition, its inner loop in `loop_points`
  std::vector<OccupiedSpan> occupied;  // keyed by state
  std::vector<PodVector<uint32_t>> by_frame;
  std::vector<FrameRoutes> frames;
  PodVector<scav_point> routed;
  PodVector<scav_span> net_span;
  PodVector<scav_rect> walls, held;
  PodVector<uint32_t> enclosing;  // parallel to states: `enclosing_state` of each
  // The live states each state encloses, as lists threaded through `kid_next`
  // from `kid_head`, and the live states a gather must always visit.
  PodVector<uint32_t> kid_head, kid_next, loose;
  PodVector<Gap> gaps;
  PodVector<OnDivider> on_dividers;  // the divider ends planned so far
  PodVector<std::array<int32_t, 2>> blocks;
  PodVector<int32_t> turned;  // per transition, its routed nets' turns
};

CallScratch::CallScratch(CallScratch &&) noexcept = default;
CallScratch &CallScratch::operator=(CallScratch &&) noexcept = default;
CallScratch::~CallScratch() = default;
static_assert(std::is_nothrow_move_constructible_v<CallScratch> &&
              std::is_nothrow_move_assignable_v<CallScratch>);

// Per-thread `CallScratch` stack: each call pops one for its run and pushes it back; a
// call nested in a `parallel_for` wait takes the next.
std::vector<CallScratch> &call_stack() {
  thread_local std::vector<CallScratch> s;
  return s;
}

// Resizes `v` to `n` empty lists, each keeping its capacity.
void reset_lists(std::vector<PodVector<uint32_t>> &v, size_t n) {
  vec_resize(v, n);
  for (PodVector<uint32_t> &list : v) { list.clear(); }
}

}  // namespace

void segment_bends(SubmachineOrders const &o,
                   uint32_t segments,
                   PodVector<uint32_t> &reversed,
                   std::vector<PodVector<uint32_t>> &bends) {
  reversed.assign(segments, 0);
  for (OrderEdge const &e : o.edges) { reversed[e.segment] = e.reversed; }
  reset_lists(bends, segments);
  for (uint32_t node = 0; node < o.nodes.size(); ++node) {
    if (o.nodes[node].kind == OrderKind::Bend) {
      bends[o.nodes[node].subject].push_back(node);
    }
  }
  for (uint32_t seg = 0; seg < bends.size(); ++seg) {
    PodVector<uint32_t> &chain{ bends[seg] };
    scav_stable_sort(chain, [&](uint32_t a, uint32_t b) {
      return o.nodes[a].rank < o.nodes[b].rank;
    });
    // Ranks climb in the acyclic direction; reversed edges flip to authored order.
    if (reversed[seg] != 0) {
      for (uint32_t i = 0; i < (chain.size() / 2); ++i) {
        uint32_t const other{ chain[i] };
        chain[i] = chain[chain.size() - 1 - i];
        chain[chain.size() - 1 - i] = other;
      }
    }
  }
}

Routes route_transitions(Chart const &c,
                         SplitGraph const &g,
                         SubmachineOrders const &o,
                         SizedLayout const &z,
                         scav_spaces const &s,
                         scav_profile const &p,
                         Router const &router,
                         uint32_t threads,
                         RouteCache const *reuse,
                         RouteCache *fill,
                         SearchPins const *pins,
                         bool labels) {
  Routes out;
  route_transitions(out, c, g, o, z, s, p, router, threads, reuse, fill, pins, labels);
  return out;
}

void route_transitions(Routes &out,
                       Chart const &c,
                       SplitGraph const &g,
                       SubmachineOrders const &o,
                       SizedLayout const &z,
                       scav_spaces const &s,
                       scav_profile const &p,
                       Router const &router,
                       uint32_t threads,
                       RouteCache const *reuse,
                       RouteCache *fill,
                       SearchPins const *pins,
                       bool labels,
                       RouteStop *stop) {
  out.points.clear();
  out.slots.clear();
  out.placed.clear();
  out.outside_region = 0;
  out.unreachable = 0;
  out.too_large = 0;
  out.reseated = 0;
  out.occupied = 0;
  std::vector<CallScratch> &stack{ call_stack() };
  CallScratch cs{ stack.empty() ? CallScratch{} : std::move(stack.back()) };
  if (!stack.empty()) { stack.pop_back(); }
  // End pins at portless ends as `faces[end][seg]`; INVALID where unpinned, both empty
  // with no end pins.
  std::array<PodVector<uint32_t>, 2> &faces{ cs.faces };
  for (PodVector<uint32_t> &side : faces) { side.clear(); }
  if ((pins != nullptr) && !pins->ends.empty()) {
    for (PodVector<uint32_t> &side : faces) { side.assign(g.segments.size(), INVALID); }
    for (EndPin const &fp : pins->ends) {
      if ((fp.trans.v == INVALID) || (fp.trans.v >= g.trans_segments.size()) ||
          (fp.end > 1) || (fp.face > 3)) {
        continue;
      }
      Span const segs{ g.trans_segments[fp.trans.v] };
      if (fp.leg >= segs.len) { continue; }
      uint32_t const seg{ segs.off + fp.leg };
      if (((fp.end == 0) ? g.segments[seg].src_port : g.segments[seg].dst_port) !=
          INVALID) {
        continue;
      }
      faces[fp.end][seg] = fp.face;
    }
  }
  if (fill != nullptr) {
    vec_assign(fill->frame, c.submachines.size(), {});
    fill->faceable.assign(size_t{ 2 } * g.segments.size(), 0);
  }
  uint32_t const n{ static_cast<uint32_t>(c.transitions.size()) };
  out.route.assign(n, {});
  out.port.assign(n, {});
  out.failed.assign(n, 0);

  // Each port's segment, and each segment's bend nodes from source to destination.
  PodVector<uint32_t> &port_seg{ cs.port_seg };
  port_seg.assign(g.ports.size(), INVALID);
  for (uint32_t seg = 0; seg < g.segments.size(); ++seg) {
    if (o.seg_port[seg] != INVALID) { port_seg[o.seg_port[seg]] = seg; }
  }
  std::vector<PodVector<uint32_t>> &seg_bends{ cs.seg_bends };
  segment_bends(o, static_cast<uint32_t>(g.segments.size()), cs.seg_reversed, seg_bends);

  // Each inner loop's four points out of its state's border and back, in its row of the
  // state's loop room; `occupied` gets its ends' run on each face they touch, padded.
  PodVector<scav_rect> &loop_row{ cs.loop_row };
  loop_rows(c, z, s, p, cs.loop_label, loop_row);
  PodVector<scav_point> &loop_points{ cs.loop_points };
  loop_points.clear();
  PodVector<scav_span> &loop_span{ cs.loop_span };
  loop_span.assign(n, scav_span{});
  std::vector<OccupiedSpan> &occupied{ cs.occupied };
  occupied.clear();
  int32_t const clear{ route_clearance(p) };
  for (uint32_t t = 0; t < n; ++t) {
    if ((g.trans_segments[t].len == 0) || !inner_loop(c, t)) { continue; }
    uint32_t const st{ c.transitions[t].src.v };
    scav_rect const r{ z.state[st] };
    scav_rect const row{ loop_row[t] };
    uint32_t const exit{ loop_place(z, st).face };
    bool const vertical{ exit >= 2 };
    int32_t const edge{ loop_boundary(z, st, exit) };
    int32_t const lane{ imin(scav::loop_row(p, cs.loop_label[t], vertical).lane,
                             vertical ? row.w : row.h) };
    int32_t const first{ vertical
                             ? (row.x + floor_div(row.w - lane, 2))
                             : (row.y + floor_div(row.h - lane, 2)) };  // the first leg
    int32_t leg{ (exit == 0) ? (row.x + loop_reach(p))
                             : ((row.x + row.w) - loop_reach(p)) };
    if (vertical) {
      leg = (exit == 2) ? (row.y + loop_reach(p)) : ((row.y + row.h) - loop_reach(p));
    }
    auto const at = [vertical](int32_t along, int32_t across) {
      return vertical ? scav_point{ .x = across, .y = along }
                      : scav_point{ .x = along, .y = across };
    };
    uint32_t const off{ static_cast<uint32_t>(loop_points.size()) };
    loop_span[t] = { .off = off, .len = 4 };
    loop_points.push_back(at(edge, first));
    loop_points.push_back(at(leg, first));
    loop_points.push_back(at(leg, first + lane));
    loop_points.push_back(at(edge, first + lane));
    loop_occupied({ loop_points[off], loop_points[off + 3] }, r, st, clear, occupied);
  }

  // A point on face `face` of state `st` moved along it out of the state's occupied spans,
  // held `border_band` off its corners; left in place and counted where none is free.
  auto const clear_of_loops = [&](uint32_t st, uint32_t face, scav_point at) {
    if ((face >= 4) || occupied.empty()) { return at; }
    scav_rect const &r{ z.state[st] };
    int32_t &pos{ (face < 2) ? at.y : at.x };
    if (!occupied_at(occupied, st, face, pos)) { return at; }
    int32_t const lo{ (face < 2) ? r.y : r.x };
    int32_t const len{ (face < 2) ? r.h : r.w };
    int32_t const inset{ imin(border_band(p), len / 2) };
    if (!occupied_free(occupied, st, face, lo + inset, (lo + len) - inset, pos)) {
      ++out.occupied;
    }
    return at;
  };

  // A slot sits on the crossed box's border on segment `seg`'s side, at its boundary
  // node's coordinate along that side, clear of the box's occupied spans; at the box
  // centre when the segment has no node.
  auto const slot_of = [&](uint32_t port, uint32_t seg) {
    SplitPort const &pt{ g.ports[port] };
    uint32_t const node{ (seg == INVALID) ? INVALID : o.seg_node[seg] };
    bool const on_state{ pt.state.v != INVALID };
    scav_rect const box{ on_state ? z.state[pt.state.v] : z.sub[pt.sub.v] };
    uint32_t const depth{ on_state ? g.state_depth[pt.state.v]
                                   : g.state_depth[c.submachines[pt.sub.v].owner.v] + 1 };
    if (node == INVALID) {
      scav_point const at{ centre(box) };
      return scav_port_slot{ .x = at.x, .y = at.y, .side = 0, .boundary_depth = depth };
    }
    uint32_t const side{ o.seg_side[seg] };
    scav_point at{ z.node[node] };
    switch (side) {
      case 0: at.x = box.x; break;
      case 1: at.x = box.x + box.w; break;
      case 2: at.y = box.y; break;
      default: at.y = box.y + box.h; break;
    }
    if (on_state) { at = clear_of_loops(pt.state.v, side, at); }
    return scav_port_slot{ .x = at.x, .y = at.y, .side = side, .boundary_depth = depth };
  };

  PodVector<Gap> &gaps{ cs.gaps };
  region_gaps(c, z, gaps);
  cs.on_dividers.clear();
  DividerRoom const room{ .clear = clear,
                          .pitch = seat_pitch(p),
                          .band = border_band(p),
                          .bumper = box_clearance(p) };

  // The state segment `seg` starts (`end` 0) or finishes (1) on: its box, or the state a
  // port there sits on; INVALID for an inner face or a divider.
  auto const met = [&](uint32_t seg, uint32_t end) {
    SplitSegment const &sg{ g.segments[seg] };
    uint32_t const port{ (end == 0) ? sg.src_port : sg.dst_port };
    if (port != INVALID) { return g.ports[port].state.v; }
    if (((end == 0) ? sg.src_inner : sg.dst_inner) != 0) { return INVALID; }
    Transition const &tr{ c.transitions[sg.trans.v] };
    return ((end == 0) ? tr.src : tr.dst).v;
  };

  // A divider port's slot: on the divider of the gap its route crosses, level with the
  // first with room of the source region's boundary node, the target region's, and the
  // point the route reaches the divider from, where each node faces the gap. With no gap,
  // on the source region's border at its node.
  auto const divider_slot = [&](uint32_t port, uint32_t seg, scav_point from) {
    SplitPort const &pt{ g.ports[port] };
    uint32_t const crossed{ gap_toward(gaps, z, pt.sub.v, pt.into.v) };
    if (crossed == INVALID) { return slot_of(port, seg); }
    Gap const &gap{ gaps[crossed] };
    uint32_t const other{ (gap.low == pt.sub.v) ? gap.high : gap.low };
    std::array<DividerSide, 2> const sides{
      DividerSide{ .region = pt.sub.v, .meets = met(seg, 0) },
      DividerSide{ .region = other,
                   .meets = (other == pt.into.v) ? met(seg + 1, 1) : INVALID }
    };
    auto const level = [&gap](scav_point v) { return gap.vertical ? v.y : v.x; };
    std::array<int32_t, 3> want{};
    uint32_t wanted{ 0 };
    for (uint32_t const side : { 0U, 1U }) {
      uint32_t const at{ seg + side };  // the leg whose boundary node stands for the port
      uint32_t const m{ (side == 0) ? pt.sub.v : pt.into.v };
      uint32_t const node{ o.seg_node[at] };
      if ((node == INVALID) || (o.seg_port[at] != port) ||
          ((gap.low != m) && (gap.high != m))) {
        continue;
      }
      uint32_t const facing{ (gap.vertical ? 0U : 2U) + ((gap.low == m) ? 1U : 0U) };
      if (o.seg_side[at] == facing) { want[wanted++] = level(z.node[node]); }
    }
    PodVector<uint32_t> const &bends{ seg_bends[seg] };
    want[wanted++] = level(bends.empty() ? from : z.node[bends.back()]);
    int32_t const along{
      on_divider(c, z, gap, want, wanted, sides, room, cs.on_dividers, cs.blocks)
    };
    uint32_t const side{ (gap.vertical ? 0U : 2U) + ((gap.low == pt.sub.v) ? 1U : 0U) };
    return scav_port_slot{ .x = gap.vertical ? gap.line : along,
                           .y = gap.vertical ? along : gap.line,
                           .side = side,
                           .boundary_depth =
                               g.state_depth[c.submachines[pt.sub.v].owner.v] + 1 };
  };

  // An inner-face end of `frame` on its owner's border, clear of the owner's occupied
  // spans; on a divider, with room there for a route meeting state `meets` next.
  auto const inner_end = [&](uint32_t frame, scav_point node, uint32_t meets) {
    scav_point at{ on_owner_border(c, z, frame, node) };
    if (frame >= c.submachines.size()) { return at; }
    uint32_t const in_gap{ gap_of(gaps, frame, at) };
    if (in_gap != INVALID) {
      Gap const &gap{ gaps[in_gap] };
      int32_t &along{ gap.vertical ? at.y : at.x };
      along = on_divider(c,
                         z,
                         gap,
                         { along, 0, 0 },
                         1,
                         { DividerSide{ .region = frame, .meets = meets }, DividerSide{} },
                         room,
                         cs.on_dividers,
                         cs.blocks);
      return at;
    }
    uint32_t const owner{ c.submachines[frame].owner.v };
    return (owner < z.state.size())
               ? clear_of_loops(owner, face_of(at, z.state[owner]), at)
               : at;
  };

  // Plans every net before routing any; port slots are in transition order.
  PodVector<Planned> &planned{ cs.planned };
  planned.clear();
  PodVector<Span> &trans_nets{ cs.trans_nets };
  trans_nets.assign(n, Span{});
  cs.slot_port.clear();
  for (uint32_t t = 0; t < n; ++t) {
    Span const segs{ g.trans_segments[t] };
    if (segs.len == 0) { continue; }
    Transition const &tr{ c.transitions[t] };
    uint32_t const first_net{ static_cast<uint32_t>(planned.size()) };
    uint32_t const first_slot{ static_cast<uint32_t>(out.slots.size()) };

    bool const looped{ inner_loop(c, t) };  // laid out above
    if (!looped && (tr.src == tr.dst)) {
      // Self-loop: both ends name the state; the router seats them on its least-used face.
      uint32_t const frame{ g.segments[segs.off].frame.v };
      scav_point const mid{ centre(z.state[tr.src.v]) };
      planned.push_back({ .frame = frame,
                          .src = mid,
                          .dst = mid,
                          .src_state = tr.src.v,
                          .dst_state = tr.src.v,
                          .seg = segs.off,
                          .loop = 2 * p.pad,
                          .loop_state = tr.src.v,
                          .src_stubbed = 0,
                          .dst_stubbed = 0,
                          .src_stub = {},
                          .dst_stub = {} });
    } else if (!looped) {
      // An end inside its own endpoint state sits at the segment's boundary node on that
      // state's inner face; it names no obstacle and no slot.
      uint32_t const head{ o.seg_node[segs.off] };
      bool const head_inner{ (g.segments[segs.off].src_inner != 0) && (head != INVALID) };
      scav_point at{ head_inner ? inner_end(g.segments[segs.off].frame.v,
                                            z.node[head],
                                            met(segs.off, 1))
                                : centre(z.state[tr.src.v]) };
      uint32_t at_state{ head_inner ? INVALID : tr.src.v };
      for (uint32_t k = 0; k < segs.len; ++k) {
        uint32_t const seg{ segs.off + k };
        uint32_t const port{ g.segments[seg].dst_port };
        uint32_t const tail{ o.seg_node[seg] };
        bool const tail_inner{ (g.segments[seg].dst_inner != 0) && (tail != INVALID) };
        scav_point end{};
        uint32_t end_state{ INVALID };
        if (port != INVALID) {
          scav_port_slot const slot{ (g.ports[port].into.v != INVALID)
                                         ? divider_slot(port, seg, at)
                                         : slot_of(port, port_seg[port]) };
          out.slots.push_back(slot);
          cs.slot_port.push_back(port);
          end = { .x = slot.x, .y = slot.y };
        } else if (tail_inner) {
          end = inner_end(g.segments[seg].frame.v, z.node[tail], met(seg, 0));
        } else {
          end = centre(z.state[tr.dst.v]);
          end_state = tr.dst.v;
        }
        uint32_t const frame{ g.segments[seg].frame.v };
        uint32_t const from_port{ g.segments[seg].src_port };
        // An external route's leg between a box and a port on its border, or between two
        // ports on one face of a box, is a loop off that box.
        uint32_t loop_state{ INVALID };
        if (tr.kind == TransKind::External) {
          bool const from_slot{ from_port < g.ports.size() };
          if ((at_state != INVALID) && (port != INVALID) &&
              (g.ports[port].state.v == at_state)) {
            loop_state = at_state;
          } else if ((end_state != INVALID) && from_slot &&
                     (g.ports[from_port].state.v == end_state)) {
            loop_state = end_state;
          } else if ((port != INVALID) && from_slot &&
                     (out.slots.size() >= (first_slot + 2)) &&
                     (g.ports[port].state.v != INVALID) &&
                     (g.ports[port].state == g.ports[from_port].state) &&
                     (out.slots[out.slots.size() - 2].side == out.slots.back().side)) {
            loop_state = g.ports[port].state.v;
          }
        }
        planned.push_back({ .frame = frame,
                            .src = at,
                            .dst = end,
                            .src_state = at_state,
                            .dst_state = end_state,
                            .seg = seg,
                            .loop = (loop_state != INVALID) ? (2 * p.pad) : 0,
                            .loop_state = loop_state,
                            .src_stubbed = 0,
                            .dst_stubbed = 0,
                            .src_stub = {},
                            .dst_stub = {} });
        at = end;
        at_state = end_state;
      }
    }
    trans_nets[t] =
        make_span(first_net, static_cast<uint32_t>(planned.size()) - first_net);
    out.port[t] = { .off = first_slot,
                    .len = static_cast<uint32_t>(out.slots.size()) - first_slot };
  }
  slide_slots(c,
              g,
              z,
              p,
              seg_bends,
              trans_nets,
              out.port,
              cs.slot_port,
              occupied,
              out.slots,
              planned);
  // Where a leg square from divider end `end` into `frame` meets the net's other end: on
  // box `st`'s face level with `end`, or at point `other` level with it, with no other
  // state of `frame` between; false where it does not.
  auto const straight_in = [&](uint32_t frame,
                               scav_point end,
                               uint32_t st,
                               scav_point other,
                               scav_point &at) {
    uint32_t const in_gap{ gap_of(gaps, frame, end) };
    if (in_gap == INVALID) { return false; }
    Gap const &gap{ gaps[in_gap] };
    bool const low{ gap.low == frame };
    int32_t const along{ gap.vertical ? end.y : end.x };
    at = other;
    if (st < c.states.size()) {
      scav_rect const &r{ z.state[st] };
      int32_t const lo{ gap.vertical ? r.y : r.x };
      int32_t const len{ gap.vertical ? r.h : r.w };
      int32_t const arc{ state_corner_radius(c.states[st].kind, r, z.before[st].x - r.x) };
      int32_t const inset{ imin(seat_inset(clear, arc), len / 2) };
      bool const level{ kind_inscribed(c.states[st].kind)
                            ? (along == (lo + floor_div(len, 2)))
                            : ((along >= (lo + inset)) &&
                               (along <= ((lo + len) - inset))) };
      if (!level) { return false; }
      int32_t const low_face{ gap.vertical ? r.x : r.y };
      at = end;
      (gap.vertical ? at.x : at.y) =
          low ? (low_face + (gap.vertical ? r.w : r.h)) : low_face;
    } else if ((gap.vertical ? at.y : at.x) != along) {
      return false;
    }
    int32_t const across{ gap.vertical ? at.x : at.y };
    if (low ? (across > gap_face(gap, frame)) : (across < gap_face(gap, frame))) {
      return false;
    }
    Span const kids{ c.submachines[frame].children };
    for (uint32_t k = 0; k < kids.len; ++k) {
      uint32_t const kid{ c.state_ids[kids.off + k].v };
      if ((kid != st) && (c.states[kid].live != 0) &&
          overlaps(span_rect(end, at), z.state[kid])) {
        return false;
      }
    }
    return true;
  };

  // An end in a gap beside its frame's region leaves square to the divider; where
  // `straight_in` reaches the net's other end, that leg is the whole net, and a box end
  // sits on its face.
  for (Planned &pn : planned) {
    if (pn.src_state == INVALID) {
      pn.src_stubbed =
          gap_stub(c, z, gaps, room.band, room.bumper, pn.frame, pn.src, pn.src_stub) ? 1U
                                                                                      : 0U;
    }
    if (pn.dst_state == INVALID) {
      pn.dst_stubbed =
          gap_stub(c, z, gaps, room.band, room.bumper, pn.frame, pn.dst, pn.dst_stub) ? 1U
                                                                                      : 0U;
    }
    scav_point at{};
    if ((pn.src_stubbed != 0) && (pn.dst_stubbed == 0) &&
        straight_in(pn.frame, pn.src, pn.dst_state, pn.dst, at)) {
      pn.dst = at;
      pn.dst_state = INVALID;
      pn.src_stub = at;
    } else if ((pn.dst_stubbed != 0) && (pn.src_stubbed == 0) &&
               straight_in(pn.frame, pn.dst, pn.src_state, pn.src, at)) {
      pn.src = at;
      pn.src_state = INVALID;
      pn.dst_stub = at;
    }
  }

  // One batch per frame, in submachine order, of nets in `(transition, ordinal)` order.
  std::vector<PodVector<uint32_t>> &by_frame{ cs.by_frame };
  reset_lists(by_frame, c.submachines.size());
  for (uint32_t i = 0; i < planned.size(); ++i) {
    if (planned[i].frame < by_frame.size()) { by_frame[planned[i].frame].push_back(i); }
  }

  int32_t const margin{ router.margin(p) };
  int32_t const pitch{ imax(route_clearance(p), p.font_size_grid) };  // nudging's lanes
  scav_rect const domain{ .x = COORD_MIN,
                          .y = COORD_MIN,
                          .w = 2 * COORD_MAX,
                          .h = 2 * COORD_MAX };
  std::vector<FrameRoutes> &frames{ cs.frames };
  frames.resize(by_frame.size());
  for (FrameRoutes &fr : frames) {
    fr.points.clear();
    fr.net_points.clear();
    fr.metrics.clear();
  }

  // Every obstacle of a frame is loose or enclosed by a state on the owner's chain. A
  // loose state has no enclosing state, or lies outside its enclosing state's box.
  uint32_t const state_count{ static_cast<uint32_t>(c.states.size()) };
  PodVector<uint32_t> &enclosing{ cs.enclosing };
  enclosing.resize(state_count);
  for (uint32_t st = 0; st < state_count; ++st) {
    enclosing[st] = enclosing_state(c, { st }).v;
  }
  PodVector<uint32_t> &kid_head{ cs.kid_head };
  PodVector<uint32_t> &kid_next{ cs.kid_next };
  PodVector<uint32_t> &loose{ cs.loose };
  kid_head.assign(state_count, INVALID);
  kid_next.resize(state_count);
  loose.clear();
  for (uint32_t st = 0; st < state_count; ++st) {
    if (c.states[st].live == 0) { continue; }
    uint32_t const up{ enclosing[st] };
    if (up >= state_count) {
      loose.push_back(st);
      continue;
    }
    kid_next[st] = kid_head[up];
    kid_head[up] = st;
    if (!contains(z.state[up], z.state[st])) { loose.push_back(st); }
  }

  // Writes only `frames[m]`, `fill`'s entries for frame `m`, and `sc`.
  auto const route_frame = [&](uint32_t m, FrameScratch &sc) {
    TraceFrame const traced{ SubmachineId{ m } };
    RouteInput &in{ sc.in };
    RouteOutput &ro{ sc.ro };
    in.obstacles.clear();
    in.inscribed.clear();
    in.corner.clear();
    in.nets.clear();
    in.waypoints.clear();
    sc.obstacle_states.clear();

    // The frame's rect grown to cover every end, bend and loop reach of its nets.
    scav_rect region{ z.sub[m] };
    auto const cover = [&region](scav_point at) {
      int32_t const right{ imax(region.x + region.w, at.x) };
      int32_t const bottom{ imax(region.y + region.h, at.y) };
      region.x = imin(region.x, at.x);
      region.y = imin(region.y, at.y);
      region.w = right - region.x;
      region.h = bottom - region.y;
    };
    for (uint32_t const i : by_frame[m]) {
      cover(planned[i].src);
      cover(planned[i].dst);
      for (uint32_t const bend : seg_bends[planned[i].seg]) { cover(z.node[bend]); }
      if ((planned[i].loop > 0) && (planned[i].loop_state != INVALID)) {
        scav_rect const &r{ z.state[planned[i].loop_state] };
        int32_t const reach{ planned[i].loop };
        cover({ .x = r.x - reach, .y = r.y - reach });
        cover({ .x = r.x + r.w + reach, .y = r.y + r.h + reach });
      }
    }

    region.x -= margin;
    region.y -= margin;
    region.w += 2 * margin;
    region.h += 2 * margin;
    in.region = region;

    // Every live box overlapping the region and not enclosing the frame, outermost only,
    // in state order. The chain matches `ancestor_or_self`.
    StateId const owner{ c.submachines[m].owner };
    sc.chain.clear();
    uint32_t link{ owner.v };
    for (uint32_t step = 0; (step < state_count) && (link != INVALID); ++step) {
      sc.chain.push_back(link);
      sc.in_chain[link] = 1;
      link = enclosing[link];
    }
    auto const pick = [&sc](uint32_t st) {
      sc.pick[st / 64U] |= uint64_t{ 1 } << (st % 64U);
    };
    for (uint32_t const st : loose) { pick(st); }
    for (uint32_t const a : sc.chain) {
      for (uint32_t k{ kid_head[a] }; k != INVALID; k = kid_next[k]) { pick(k); }
    }
    auto const shields = [&](uint32_t st) {
      uint32_t const up{ enclosing[st] };
      if (up == INVALID) { return false; }
      return (sc.in_chain[up] == 0) && overlaps(region, z.state[up]);
    };
    for (uint32_t w = 0; w < sc.pick.size(); ++w) {
      uint64_t bits{ sc.pick[w] };
      sc.pick[w] = 0;
      while (bits != 0) {
        uint32_t const st{ (w * 64U) + static_cast<uint32_t>(std::countr_zero(bits)) };
        bits &= bits - 1;
        if ((c.states[st].live == 0) || !overlaps(region, z.state[st])) { continue; }
        if ((sc.in_chain[st] != 0) || shields(st)) { continue; }
        sc.obstacle_index[st] = static_cast<uint32_t>(in.obstacles.size());
        sc.obstacle_states.push_back(st);
        in.obstacles.push_back(z.state[st]);
        in.inscribed.push_back(kind_inscribed(c.states[st].kind) ? 1U : 0U);
        in.corner.push_back(state_corner_radius(c.states[st].kind,
                                                z.state[st],
                                                z.before[st].x - z.state[st].x));
      }
    }
    // The walls (bands and loop rooms) of the owner's chain that overlap the region.
    in.first_wall = static_cast<uint32_t>(in.obstacles.size());
    for (uint32_t const a : sc.chain) {
      sc.in_chain[a] = 0;
      for (scav_rect const &band : state_walls(z, a)) {
        if ((band.w > 0) && (band.h > 0) && overlaps(region, band)) {
          in.obstacles.push_back(band);
          in.inscribed.push_back(0U);
          in.corner.push_back(0);
        }
      }
    }
    in.enclosure = (owner.v == INVALID) ? scav_rect{} : z.state[owner.v];
    // Each gap beside this region, unless an end of the frame's nets lies beyond it.
    in.gaps.clear();
    for (Gap const &gap : gaps) {
      if ((gap.low != m) && (gap.high != m)) { continue; }
      bool const low{ gap.low == m };
      int32_t const far{ gap_face(gap, low ? gap.high : gap.low) };
      bool beyond{ false };
      for (uint32_t const i : by_frame[m]) {
        for (scav_point const at : { planned[i].src, planned[i].dst }) {
          int32_t const across{ gap.vertical ? at.x : at.y };
          beyond = beyond || (low ? (across > far) : (across < far));
        }
      }
      if (!beyond) { in.gaps.push_back(gap.rect); }
    }
    in.occupied.clear();
    for (OccupiedSpan const &span : occupied) {
      if (sc.obstacle_index[span.obstacle] == INVALID) { continue; }
      OccupiedSpan here{ span };
      here.obstacle = sc.obstacle_index[span.obstacle];
      vec_push_back(in.occupied, here);
    }
    for (uint32_t const i : by_frame[m]) {
      Planned const &pn{ planned[i] };
      RouteNet net{ .src = pn.src, .dst = pn.dst };
      if (pn.src_state != INVALID) { net.src_obstacle = sc.obstacle_index[pn.src_state]; }
      if (pn.dst_state != INVALID) { net.dst_obstacle = sc.obstacle_index[pn.dst_state]; }
      net.waypoint_off = static_cast<uint32_t>(in.waypoints.size());
      for (uint32_t const bend : seg_bends[pn.seg]) {
        in.waypoints.push_back(z.node[bend]);
      }
      net.waypoint_len = static_cast<uint32_t>(in.waypoints.size()) - net.waypoint_off;
      if (!faces[0].empty()) {
        net.src_face = faces[0][pn.seg];
        net.dst_face = faces[1][pn.seg];
      }
      net.loop = pn.loop;
      if ((pn.src_state == INVALID) && (pn.dst_state == INVALID) &&
          (pn.loop_state != INVALID)) {
        net.loop_box = sc.obstacle_index[pn.loop_state];
      }
      // A transition's own ends keep its clears, on its first and last segments.
      uint32_t const t{ g.segments[pn.seg].trans.v };
      if ((s.path_clear != nullptr) && (t < s.n_path_clear) &&
          (t < g.trans_segments.size())) {
        Span const segs{ g.trans_segments[t] };
        if (pn.seg == segs.off) { net.src_clear = s.path_clear[t].src; }
        if ((pn.seg + 1) == (segs.off + segs.len)) { net.dst_clear = s.path_clear[t].dst; }
      }
      net.trans = g.segments[pn.seg].trans.v;
      net.seg = pn.seg;
      // An out-and-back route's legs in one frame keep clear of each other.
      for (uint32_t k = 0; k < in.nets.size(); ++k) {
        RouteNet const &had{ in.nets[k] };
        if ((had.trans == net.trans) && ((had.seg + 1) < net.seg)) { net.apart = k; }
      }
      if (pn.seg < z.lean.size()) { net.lean = z.lean[pn.seg]; }
      net.src_stubbed = pn.src_stubbed;
      net.dst_stubbed = pn.dst_stubbed;
      net.src_stub = pn.src_stub;
      net.dst_stub = pn.dst_stub;
      trace_emit({ .kind = TraceKind::NetPlanned,
                   .net = { .seg = pn.seg,
                            .trans = g.segments[pn.seg].trans.v,
                            .waypoints = net.waypoint_len,
                            .sx = net.src.x,
                            .sy = net.src.y,
                            .dx = net.dst.x,
                            .dy = net.dst.y } });
      for (uint32_t w = 0; w < net.waypoint_len; ++w) {
        scav_point const &at{ in.waypoints[net.waypoint_off + w] };
        trace_emit({ .kind = TraceKind::NetWaypoint, .point = { .x = at.x, .y = at.y } });
      }
      in.nets.push_back(net);
    }
    // After every net is in: a loop's `effective_faces` reads the frame's other ends.
    for (uint32_t k = 0; (fill != nullptr) && (k < by_frame[m].size()); ++k) {
      uint32_t const seg{ planned[by_frame[m][k]].seg };
      for (uint32_t end = 0; end < 2; ++end) {
        fill->faceable[(size_t{ 2 } * seg) + end] =
            static_cast<uint8_t>(router.effective_faces(in, k, end));
      }
    }
    scav_rect const frame{ (owner.v == INVALID) ? region : z.state[owner.v] };

    // A cached frame whose input matches this one up to a translation is reused, shifted.
    int32_t dx{ 0 };
    int32_t dy{ 0 };
    if ((reuse != nullptr) && (m < reuse->frame.size()) && (reuse->frame[m].valid != 0) &&
        same_but_shifted(reuse->frame[m], in, frame, dx, dy)) {
      RouteFrameCache const &had{ reuse->frame[m] };
      PodVector<scav_point> &moved{ frames[m].points };
      moved.resize(had.points.size());
      for (size_t k = 0; k < moved.size(); ++k) {
        moved[k] = { .x = had.points[k].x + dx, .y = had.points[k].y + dy };
      }
      frames[m].net_points.assign(had.net_points.begin(), had.net_points.end());
      frames[m].metrics.assign(had.metrics.begin(), had.metrics.end());
      if (fill != nullptr) {
        RouteFrameCache &to{ fill->frame[m] };
        to.valid = had.valid;
        to.frame = frame;
        to.in = in;
        to.points = moved;
        to.net_points = had.net_points;
        to.metrics = had.metrics;
      }
      for (uint32_t const st : sc.obstacle_states) { sc.obstacle_index[st] = INVALID; }
      return;
    }

    router.route(in, ro);

    // Nudges the frame's lanes against its own obstacles and the gaps between regions.
    if (margin > 0) {
      sc.own.assign(ro.net_points.size(), (owner.v == INVALID) ? domain : frame);
      sc.keep.resize(in.nets.size());
      for (size_t k = 0; k < in.nets.size(); ++k) {
        sc.keep[k] = { .src = in.nets[k].src_clear, .dst = in.nets[k].dst_clear };
      }
      sc.walls.assign(in.obstacles.begin(), in.obstacles.end());
      sc.walls.insert(sc.walls.end(), in.gaps.begin(), in.gaps.end());
      nudge_lanes(region,
                  sc.own,
                  sc.walls,
                  pitch,
                  margin,
                  border_band(p),
                  ro.net_points,
                  ro.points,
                  sc.keep.data(),
                  static_cast<uint32_t>(sc.keep.size()));
    }

    frames[m].points = ro.points;
    frames[m].net_points = ro.net_points;
    frames[m].metrics = ro.metrics;
    if (fill != nullptr) {
      fill->frame[m] = { .valid = 1,
                         .frame = frame,
                         .in = in,
                         .points = ro.points,
                         .net_points = ro.net_points,
                         .metrics = ro.metrics };
    }
    for (uint32_t const st : sc.obstacle_states) { sc.obstacle_index[st] = INVALID; }
  };

  // Frames `first` onward of `count`, in order on this thread's scratch.
  auto const route_frames = [&](uint32_t first, uint32_t count) {
    FrameScratch &sc{ frame_scratch() };
    sc.in.profile = p;
    sc.obstacle_index.assign(c.states.size(), INVALID);
    sc.in_chain.assign(c.states.size(), 0);
    sc.pick.assign((size_t{ state_count } + 63) / 64, 0);
    for (uint32_t m = first; (m < (first + count)) && (m < by_frame.size()); ++m) {
      if (by_frame[m].empty()) { continue; }
      route_frame(m, sc);
      if (stop == nullptr) { continue; }
      count_turns(frames[m], by_frame[m], planned, g, *stop->bends, cs.turned, stop->sum);
      stop->reached = stop->floor + (stop->per_bend * stop->sum);
      if (stop->reached >= stop->at) {
        stop->stopped = true;
        return;
      }
    }
  };
  if (stop != nullptr) {
    cs.turned.assign(n, 0);
    stop->sum = 0;
    for (int32_t const b : *stop->bends) { stop->sum += b; }
    route_frames(0, static_cast<uint32_t>(by_frame.size()));
    if (stop->stopped) {
      stack.push_back(std::move(cs));
      return;
    }
  } else {
    uint32_t const shards{ layout_shard_count(c) };
    parallel_for(shards, threads, [&](uint32_t shard) {
      scav_span const mine{
        shard_range(shard, shards, static_cast<uint32_t>(by_frame.size()))
      };
      if (mine.len != 0) { route_frames(mine.off, mine.len); }
    });
  }

  // Merges in frame order; totals and points are the same at every worker count.
  PodVector<scav_point> &routed{ cs.routed };
  routed.clear();
  PodVector<scav_span> &net_span{ cs.net_span };
  net_span.assign(planned.size(), scav_span{});
  for (uint32_t m = 0; m < by_frame.size(); ++m) {
    FrameRoutes const &fr{ frames[m] };
    for (uint32_t j = 0; j < by_frame[m].size(); ++j) {
      scav_span const at{ (j < fr.net_points.size()) ? fr.net_points[j] : scav_span{} };
      if (j < fr.metrics.size()) {
        out.reseated += static_cast<uint32_t>(fr.metrics[j].reseated);
        out.occupied += static_cast<uint32_t>(fr.metrics[j].occupied);
        if (fr.metrics[j].failed != RouteFailure::None) {
          out.failed[g.segments[planned[by_frame[m][j]].seg].trans.v] = 1;
          trace_emit({ .kind = TraceKind::RouteDegraded,
                       .frame = m,
                       .seg = { .seg = planned[by_frame[m][j]].seg } });
        }
        switch (fr.metrics[j].failed) {
          case RouteFailure::OutsideRegion: ++out.outside_region; break;
          case RouteFailure::Unreachable: ++out.unreachable; break;
          case RouteFailure::TooLarge: ++out.too_large; break;
          case RouteFailure::None: break;
        }
      }
      uint32_t const off{ static_cast<uint32_t>(routed.size()) };
      for (uint32_t k = 0; k < at.len; ++k) { routed.push_back(fr.points[at.off + k]); }
      net_span[by_frame[m][j]] = { .off = off, .len = at.len };
    }
  }

  // Lays each transition's loop points and nets end to end; a net starting on the last
  // point laid drops that point, and any other start leaves a break in the polyline.
  out.points.reserve(routed.size());
  for (uint32_t t = 0; t < n; ++t) {
    Span const nets{ trans_nets[t] };
    scav_span const loop{ loop_span[t] };
    if ((nets.len == 0) && (loop.len == 0)) { continue; }
    uint32_t const first_point{ static_cast<uint32_t>(out.points.size()) };
    for (uint32_t k = 0; k < loop.len; ++k) {
      out.points.push_back(loop_points[loop.off + k]);
    }
    for (uint32_t j = 0; j < nets.len; ++j) {
      scav_span const at{ net_span[nets.off + j] };
      if (at.len == 0) { continue; }
      bool const joined{ (out.points.size() > first_point) &&
                         same(out.points.back(), routed[at.off]) };
      for (uint32_t k = (joined ? 1U : 0U); k < at.len; ++k) {
        out.points.push_back(routed[at.off + k]);
      }
    }
    uint32_t const count{ static_cast<uint32_t>(out.points.size()) - first_point };
    out.route[t] = { .off = first_point, .len = count };
  }

  // Nudges the composed polylines chart-wide, for lanes shared across frames or segments.
  if (margin > 0) {
    PodVector<scav_rect> &walls{ cs.walls };
    walls.clear();
    for (uint32_t st = 0; st < c.states.size(); ++st) {
      if ((c.states[st].live == 0) || (z.state[st].w == 0) || (z.state[st].h == 0)) {
        continue;
      }
      walls.push_back(z.state[st]);
      for (scav_rect const &band : state_walls(z, st)) {
        if ((band.w > 0) && (band.h > 0)) { walls.push_back(band); }
      }
    }
    for (Gap const &gap : gaps) { walls.push_back(gap.rect); }
    // Bounds each transition by the innermost state strictly enclosing both its ends, or
    // the coordinate domain where none does; an inner loop by its own state.
    PodVector<scav_rect> &held{ cs.held };
    held.assign(out.route.size(), domain);
    for (uint32_t t = 0; t < out.route.size(); ++t) {
      if (t >= c.transitions.size()) { continue; }
      Transition const &tr{ c.transitions[t] };
      StateId const both{ g.trans_common[t].state };
      StateId const above{ ((both == tr.src) || (both == tr.dst))
                               ? enclosing_state(c, both)
                               : both };
      if (above.v != INVALID) { held[t] = z.state[above.v]; }
      if (inner_loop(c, t)) { held[t] = z.state[tr.src.v]; }
    }
    nudge_lanes(domain,
                held,
                walls,
                pitch,
                margin,
                border_band(p),
                out.route,
                out.points,
                s.path_clear,  // an end leg keeps at least its clear
                (s.path_clear != nullptr) ? s.n_path_clear : 0);
    reseat_slots(g, z, out);
  }

  if (labels) { label_routes(out, c, g, z, s, p); }
  stack.push_back(std::move(cs));
}

void reseat_slots(SplitGraph const &g, SizedLayout const &z, Routes &out) {
  for (uint32_t t = 0; t < out.port.size(); ++t) { reseat_trans_slots(g, z, t, out); }
}

void label_routes(Routes &out,
                  Chart const &c,
                  SplitGraph const &g,
                  SizedLayout const &z,
                  scav_spaces const &s,
                  scav_profile const &p) {
  place_labels(c, g, z, s, out.route, out.points, p, out.placed);
}

}  // namespace scav
