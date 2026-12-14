// The lane room the size stage reserved at each rank boundary, read against the routes
// drawn through it.

#include "layout/reclaim.h"

#include "layout/trace.h"
#include "scav_int.h"
#include "scav_pod_vector.h"

#include <algorithm>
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

// The box frame `m`'s routes stay inside: its owner's, or the frame's own at the root.
scav_rect frame_bound(Chart const &c, SizedLayout const &z, uint32_t m) {
  StateId const owner{ c.submachines[m].owner };
  return (owner.v == INVALID) ? z.sub[m] : z.state[owner.v];
}

// Room `room`'s gap along its frame's ranks, root-absolute.
Extent gap_of(SubmachineOrders const &o, SizedLayout const &z, LaneRoom const &room) {
  scav_point const at{ z.node[room.anchor] };
  int32_t const base{ runs_down(o, room.frame) ? at.y : at.x };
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
      int32_t const pa{ down ? a.y : a.x };
      int32_t const pb{ down ? b.y : b.x };
      if ((pa != pb) || (pa <= gap.lo) || (pa >= gap.hi)) { continue; }
      int32_t const qa{ down ? a.x : a.y };
      int32_t const qb{ down ? b.x : b.y };
      if ((imax(qa, qb) < across.lo) || (imin(qa, qb) > across.hi)) { continue; }
      scav_point const mid{ .x = (a.x / 2) + (b.x / 2), .y = (a.y / 2) + (b.y / 2) };
      if ((mid.x < bound.x) || (mid.x > (bound.x + bound.w)) || (mid.y < bound.y) ||
          (mid.y > (bound.y + bound.h))) {
        continue;
      }
      bool deeper{ false };
      for (uint32_t st = 0; (st < c.states.size()) && !deeper; ++st) {
        deeper = (c.states[st].live != 0) && (c.states[st].parent.v == m) &&
                 inside(z.state[st], mid);
      }
      if (!deeper) { at.push_back(pa); }
    }
  }
  std::ranges::sort(at);
  return static_cast<uint32_t>(std::ranges::unique(at).begin() - at.begin());
}

}  // namespace

void trace_lane_rooms(Chart const &c,
                      SubmachineOrders const &o,
                      SizedLayout const &z,
                      Routes const &r) {
  if (trace_sink() == nullptr) { return; }
  PodVector<int32_t> at;
  for (LaneRoom const &room : z.lanes) {
    Extent const gap{ gap_of(o, z, room) };
    trace_emit({ .kind = TraceKind::LanesRouted,
                 .frame = room.frame,
                 .lanes = { .boundary = room.boundary,
                            .lanes = lanes_in(c, o, z, r, room.frame, gap, at),
                            .room = room.room,
                            .lo = gap.lo,
                            .hi = gap.hi } });
  }
}

}  // namespace scav
