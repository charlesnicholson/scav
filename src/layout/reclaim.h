#ifndef SCAV_LAYOUT_RECLAIM_H_INCLUDED
#define SCAV_LAYOUT_RECLAIM_H_INCLUDED

// After routing: the lane room the size stage reserved, and the lanes routes put in it.

#include "layout/order.h"
#include "layout/route.h"
#include "layout/size.h"
#include "scav/scav_core.h"

namespace scav {

// Emits a `LanesRouted` event for each of `z`'s lane rooms.
void trace_lane_rooms(Chart const &c,
                      SubmachineOrders const &o,
                      SizedLayout const &z,
                      Routes const &r);

}  // namespace scav

#endif  // SCAV_LAYOUT_RECLAIM_H_INCLUDED
