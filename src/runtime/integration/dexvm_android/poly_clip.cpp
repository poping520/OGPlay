/*
**
** Copyright 2007, The Android Open Source Project
**
** Licensed under the Apache License, Version 2.0 (the "License");
** you may not use this file except in compliance with the License.
** You may obtain a copy of the License at
**
**     http://www.apache.org/licenses/LICENSE-2.0
**
** Unless required by applicable law or agreed to in writing, software
** distributed under the License is distributed on an "AS IS" BASIS,
** WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
** See the License for the specific language governing permissions and
** limitations under the License.
*/

/*
 * Generic Convex Polygon Scan Conversion and Clipping
 * by Paul Heckbert
 * from "Graphics Gems", Academic Press, 1990
 */

/* Based on the public domain code:
 * poly_clip.c: homogeneous 3-D convex polygon clipper
 *
 * Paul Heckbert	1985, Dec 1989
 */

#include "poly_clip.h"
#include <algorithm>

namespace ogplay::runtime::android_intrinsics {
int ClipTriangle(const std::array<ClipVertex, 3>& vertices) {
    std::array<int, 6> outside{};
    for (const auto& v : vertices)
        for (std::size_t axis = 0; axis < 3; ++axis) {
            outside[2 * axis] += v[axis] < -v[3];
            outside[2 * axis + 1] += v[axis] > v[3];
        }
    if (std::all_of(outside.begin(), outside.end(), [](int n) { return n == 0; })) return 2;
    if (std::find(outside.begin(), outside.end(), 3) != outside.end()) return 0;
    // A convex triangle gains at most one vertex per clipping plane.
    std::array<ClipVertex, 10> a, b;
    auto* p = &a;
    auto* q = &b;
    std::copy(vertices.begin(), vertices.end(), p->begin());
    std::size_t count = 3;
    for (std::size_t plane = 0; plane < 6; ++plane) {
        if (!outside[plane]) continue;
        const auto distance = [plane](const ClipVertex& v) { return (plane % 2 ? 1.f : -1.f) * v[plane / 2] - v[3]; };
        std::size_t n = 0;
        auto* u = &(*p)[count - 1];
        float tu = distance(*u);
        for (std::size_t i = 0; i < count; ++i) {
            auto& v = (*p)[i];
            const float tv = distance(v);
            if ((tu <= 0) != (tv <= 0)) {
                const float t = tu / (tu - tv);
                if (n == q->size()) return 0;
                for (std::size_t j = 0; j < 4; ++j)
                    (*q)[n][j] = (*u)[j] + t * (v[j] - (*u)[j]);
                ++n;
            }
            if (tv <= 0) {
                if (n == q->size()) return 0;
                (*q)[n++] = v;
            }
            u = &v;
            tu = tv;
        }
        if (!n) return 0;
        count = n;
        std::swap(p, q);
    }
    return 1;
}
}  // namespace ogplay::runtime::android_intrinsics
