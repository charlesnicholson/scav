#ifndef SCAV_LAYOUT_RECLAIM_H_INCLUDED
#define SCAV_LAYOUT_RECLAIM_H_INCLUDED

// After routing: closes the lane room the size stage reserved and routes left empty.

#include "layout/order.h"
#include "layout/route.h"
#include "layout/size.h"
#include "scav/scav_core.h"
#include "scav/scav_layout_c.h"

namespace scav {

// Per lane room in `z.lanes`, removes the room routes left empty from its gap and shifts
// everything beyond it inside the frame's owner, which shrinks; each owner up the chain
// closes the room it gains the same way. `r`'s points and slots move with what they lie
// in. Emits a `LanesRouted` event per room. Does nothing when `p.lane_reclaim` is 0.
void reclaim_lanes(Chart const &c,
                   SubmachineOrders const &o,
                   scav_spaces const &s,
                   scav_profile const &p,
                   SizedLayout &z,
                   Routes &r);

}  // namespace scav

#endif  // SCAV_LAYOUT_RECLAIM_H_INCLUDED
