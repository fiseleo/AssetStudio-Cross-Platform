#pragma once
#include "CoreObjects.hpp"
#include "unity/Parse.hpp"

namespace assetstudio::unity::detail {
struct ShaderLayout : Cursor {
    const UnityVersion &v;
    ShaderLayout(Cursor cursor, const UnityVersion &version) : Cursor(cursor), v(version) {}

    void array(size_t stride) {
        skip(stride * count(stride));
        align();
    }
    std::vector<uint32_t> words(size_t max) {
        std::vector<uint32_t> result(count(4, max));
        for (auto &word : result)
            word = u32();
        return result;
    }
    ShaderTable table(bool nested, size_t limit = 4096) {
        ShaderTable result;
        for (auto n = count(4, 4096); n; --n) {
            auto &row = result.emplace_back();
            if (nested)
                row = words(limit);
            else
                row.push_back(u32());
            limit -= row.size();
        }
        return result;
    }
    void pairs() {
        for (auto n = count(8, 65536); n; --n) {
            aligned();
            aligned();
        }
    }
    bool common_parameters(int patch = 1) const {
        return v.major == 2020 ? v.at_least(2020, 3, 2) : v.at_least(2021, 1, patch);
    }
    void parameters() {
        bool bindings = v.at_least(6000, 6);
        if (v.at_least(6000, 7))
            array(12); // specialization constants
        else {
            array(16); // vectors
            array(16); // matrices
        }
        array(bindings ? 24 : 16); // textures
        auto buffer = bindings ? 20u : v.at_least(2020) ? 12u : 8u;
        array(buffer);
        for (auto n = count(20, 65536); n; --n) {
            skip(4);
            array(16);
            array(16);
            for (auto k = count(24); k; --k) {
                skip(16);
                array(16);
                array(16);
            }
            skip(common_parameters(4) ? 8 : 4); // size, optional partial flag
        }
        array(buffer);
        array(bindings ? 20 : 12); // UAVs
        array(bindings ? 12 : 8); // samplers
    }
    SerializedProgram program(const char *stage) {
        SerializedProgram p;
        p.stage = stage;
        for (auto n = count(24, 65536); n; --n) {
            auto &sub = p.sub_programs.emplace_back();
            sub.blob_index = u32();
            array(2); // bind channels
            skip(4);
            array(2);
            if (!v.at_least(2021, 2))
                array(2);
            sub.hardware_tier = get<int8_t>();
            sub.gpu_type = get<int8_t>();
            align();
            parameters();
            skip(v.at_least(2021) ? 8 : 4);
        }
        if (v.major == 2021 ? v.at_least(2021, 3, 10) : v.at_least(2022, 1, 13)) {
            auto tiers = count(4, 256);
            for (unsigned tier = 0; tier < tiers; ++tier) {
                auto &row = p.player_sub_programs.emplace_back();
                for (auto n = count(20, 65536); n; --n) {
                    auto &sub = row.emplace_back();
                    sub.blob_index = u32();
                    array(2); // keywords
                    skip(8); // requirements
                    sub.gpu_type = get<int8_t>();
                    sub.hardware_tier = int(tier);
                    align();
                }
            }
            p.parameter_blob_indices = table(true, 1 << 20);
        }
        if (common_parameters())
            parameters();
        if (v.at_least(2022, 1))
            array(2);
        return p;
    }
    void state() {
        auto floats = [&](int n) {
            while (n--) {
                skip(4);
                aligned();
            }
        };
        aligned();
        floats(8 * 7); // render target blend states
        skip(4);
        floats((v.at_least(2020) ? 8 : 7) + 3 * 4 + 3 + 3 + 4); // depth, stencil, fog
        aligned(); // fog color name
        skip(8);
        pairs();
        skip(8); // LOD and lighting
    }
    ShaderPass pass() {
        ShaderPass p;
        if (v.at_least(2020, 2) && !v.at_least(2023)) {
            array(16);
            array(1);
            if (!v.at_least(2021, 2)) {
                array(2);
                array(2);
            }
        }
        for (auto n = count(8); n; --n) {
            aligned();
            skip(4);
        }
        p.type = i32();
        state();
        skip(4);
        for (auto stage : {"progVertex", "progFragment", "progGeometry", "progHull", "progDomain",
                           "progRayTracing"})
            p.programs.push_back(program(stage));
        skip(4);
        aligned();
        p.name = aligned();
        aligned();
        pairs();
        if ((v.major == 2021 && v.minor >= 2) || v.at_least(6000, 7))
            array(2);
        return p;
    }
    void read(Shader &s) {
        for (auto i = s.sub_shader_count; i; --i) {
            for (auto n = count(512, 4096); n; --n)
                s.passes.push_back(pass());
            pairs();
            skip(4);
        }
        if (v.at_least(2021, 2)) {
            for (auto n = count(4); n; --n)
                aligned();
            array(1);
        }
        auto name = aligned();
        if (!name.empty())
            s.name = std::move(name);
        aligned();
        aligned();
        pairs();
        if (v.at_least(2021))
            pairs();
        skip(4);
        s.platforms = words(4096);
        s.offsets = table(true);
        s.compressed_lengths = table(true);
        s.decompressed_lengths = table(true);
        s.compressed_blob = bytes(u32());
    }
};
} // namespace assetstudio::unity::detail
