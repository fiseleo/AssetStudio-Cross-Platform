#pragma once
#include "unity/Parse.hpp"
#include "unity/versions/UnityVersion.hpp"

namespace assetstudio::unity::detail {
inline void skip_blend_shapes(Cursor &r) {
    r.skip(40 * r.count(40));
    r.skip(12 * r.count(12));
    for (auto n = r.count(16); n; --n) {
        r.aligned();
        r.skip(12);
    }
    r.skip(4 * r.count(4));
}

// Shared by SpriteRenderData and Unity 6 SpriteInstanceData.
inline void skip_sprite_geometry(Cursor &r, const UnityVersion &v) {
    auto stride = v.at_least(2017, 3) ? 48u : 44u;
    r.skip(stride * r.count(stride));
    r.skip(r.u32());
    r.align();
    r.skip(v.at_least(2018) ? 4 : 8); // vertex count and legacy channel mask
    r.skip(4 * r.count(4));
    r.skip(r.u32());
    r.align();
    if (v.at_least(2018)) {
        r.skip(64 * r.count(64));
        if (!v.at_least(2018, 2))
            r.skip(32 * r.count(32));
    }
    if (v.at_least(6000, 5))
        skip_blend_shapes(r);
}
} // namespace assetstudio::unity::detail
