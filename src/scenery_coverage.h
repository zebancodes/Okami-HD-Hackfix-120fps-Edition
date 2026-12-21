#pragma once

#include <algorithm>
#include <cmath>

namespace scenery_coverage {

// The renderer tests axial depth. The TRE spawner tests distance to the
// player in three dimensions. Estimate the corner of the fog plane from
// view 0's ordinary perspective projection, before applying the room cap.
// Limit this allowance to 25%. It does not account for a detached camera.
inline float spawnReach(float ordinary, float fogEnd, int limit, const float* p) {
    if (!p || !(ordinary > 0 && ordinary < limit && fogEnd > 0 && fogEnd <= 1.e7f)) return ordinary;
    // RenderView_SetPerspective uses a symmetric frustum with near plane 6.
    // Reject an orthographic, off-centre or partially initialized view.
    if (!(p[0] < -.25f && p[0] >= -32 && p[5] > .25f && p[5] <= 32 &&
          std::abs(p[10]) < .001f && std::abs(p[11] - 6) < .01f && p[14] == 1)) return ordinary;
    for (int index : {1, 2, 3, 4, 6, 7, 8, 9, 12, 13, 15}) {
        if (p[index] != 0) return ordinary;
    }
    const float x = 1.f / p[0], y = 1.f / p[5];
    const float factor = std::min(1.25f, std::sqrt(1.f + x * x + y * y));
    return std::max(ordinary, std::min(float(limit), factor * fogEnd + 150.f));
}

}  // namespace scenery_coverage
