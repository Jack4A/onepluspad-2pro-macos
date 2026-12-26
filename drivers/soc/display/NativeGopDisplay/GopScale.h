// SPDX-License-Identifier: BSD-2-Clause-Patent
// Source/destination validation and hardware presentation policy.
#pragma once
#include "GopCompose.h"

namespace gopscale {

using gopcompose::BaseGeometry;
using gopcompose::Plan;
using gopcompose::Rect;

inline BaseGeometry resolve(BaseGeometry g, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
  const Rect source = gopcompose::panelRect(sw, sh), dest = gopcompose::panelRect(dw, dh);
  if (g.source.empty() || g.source.x < 0 || g.source.y < 0 || g.source.right() > sw || g.source.bottom() > sh)
    g.source = source;
  if (g.destination.empty() || g.destination.x < -65536 || g.destination.y < -65536 ||
      g.destination.right() > 65536 || g.destination.bottom() > 65536)
    g.destination = dest;
  return g;
}

inline bool identity(const BaseGeometry &g, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
  // Allocation padding beyond an unshifted native ROI is not a scale operation.
  return sw >= dw && sh >= dh && g.source == gopcompose::panelRect(dw, dh) && g.destination == g.source;
}

inline Plan plan(const gopcompose::PanelState &panel, const gopcompose::Job &job,
                 const BaseGeometry &geometry, const Rect &cursor, const Rect &whole,
                 bool scaled, bool flipEnabled, bool retryPending, bool damageOk, bool hwCursor = false)
{
  if (!scaled) {
    if (retryPending && job.kind == gopcompose::Job::kCursor) {
      auto base = job;
      base.kind = gopcompose::Job::kFull;
      return gopcompose::planJob(panel, base, cursor, whole, false, hwCursor, flipEnabled);
    }
    return gopcompose::planJob(panel, job, cursor, whole, damageOk, hwCursor, flipEnabled && retryPending);
  }
  // A refresh of an already-presented hardware-scaled surface needs no copy or cache clean.
  // A newer frame delayed by a GPU fence timeout (retryPending) still retries hardware scanout.
  if (panel.flipped && job.refresh && !retryPending)
    return Plan{};
  Plan draw;
  if (job.kind == gopcompose::Job::kNone)
    return draw;
  // A cursor snapshot following a refused base must submit that base as well.
  const bool fullJob = job.kind == gopcompose::Job::kFull || retryPending;
  if (fullJob || panel.flipped || (!panel.current && job.base)) {
    if (panel.flipped && !fullJob) {
      if (cursor.empty() && (!hwCursor || panel.cursor.empty()))
        return draw;
      if (hwCursor && flipEnabled && job.flip && !job.refresh) {
        draw.tryFlip = true;
        draw.cursorOnlyFlip = true;
      }
    }
    const bool canFlip = flipEnabled && job.base && (hwCursor || cursor.empty()) && (geometry.destination == whole || hwCursor);
    // An inset destination uses A2D with a hardware cursor. Try scaling on swaps and post-fence-timeout retries, never on ordinary refreshes.
    if (canFlip && ((!job.refresh && job.flip && fullJob) || (job.refresh && retryPending)))
      draw.tryFlip = true;
    draw.cursorForced = !hwCursor && (job.flip || (flipEnabled && retryPending)) && !cursor.empty();
    draw.rect[0] = whole;
    draw.count = 1;
    draw.full = true;
    draw.bootBack = job.flip || panel.flipped || (flipEnabled && retryPending);
    return draw;
  }
  const gopcompose::Damage damage = gopcompose::cursorDamage(panel.cursor, cursor);
  draw.count = damage.count;
  for (unsigned i = 0; i < damage.count; ++i)
    draw.rect[i] = damage.rect[i];
  return draw;
}

} // namespace gopscale
