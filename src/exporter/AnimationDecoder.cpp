#include "AnimationDecoder.hpp"
#include "unity/Parse.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace assetstudio::exporter {
using namespace unity;
using namespace unity::detail;

namespace {

uint32_t unity_crc32(std::string_view s) {
    uint32_t crc = 0xFFFFFFFFu;
    for (char c : s) {
        crc ^= static_cast<unsigned char>(c);
        for (int b = 0; b < 8; ++b)
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    return ~crc;
}

struct GenericBinding {
    uint32_t path = 0;
    uint32_t attribute = 0;
    int32_t type_id = 0;
    uint8_t is_pptr = 0;
    uint8_t is_int = 0;
    uint8_t is_ref = 0;
};

struct CurveSlot {
    size_t binding_idx = 0;
    uint8_t component = 0;
    uint8_t arity = 1;
};

struct StreamedKey {
    int32_t index = 0;
    float value = 0.0f;
};

struct StreamedFrame {
    float time = 0.0f;
    std::vector<StreamedKey> keys;
};

uint8_t binding_arity(const GenericBinding &b) {
    if (b.is_pptr || b.is_int || b.is_ref)
        return 1;
    if (b.type_id == 4) {
        switch (b.attribute) {
        case 1: // Position
        case 3: // Scale
        case 4: // EulerAngles
            return 3;
        case 2: // Rotation (quat)
            return 4;
        default:
            return 1;
        }
    }
    return 1;
}

std::vector<GenericBinding> parse_bindings(Bytes data, const SerializedFile &file) {
    std::vector<GenericBinding> out;
    if (data.empty())
        return out;
    Cursor r(data, file.header.endian);
    if (r.r.remaining() < 4)
        return out;
    const uint32_t count = r.u32();
    if (count > 131072)
        return out;
    const size_t ptr_size = file.header.version >= 14 ? 12u : 8u;
    const bool wide_type = file.version.at_least(5, 6);
    const bool has_int = file.version.at_least(2022, 1);
    const bool has_ref = file.version.at_least(2022, 2);
    const bool has_meta = file.version.at_least(6000, 5);
    size_t tail = 2u + (has_int ? 1u : 0u) + (has_ref ? 1u : 0u) + (has_meta ? 2u : 0u);
    tail = (tail + 3u) & ~size_t(3u);
    const size_t stride = 8u + ptr_size + (wide_type ? 4u : 2u) + tail;
    if (uint64_t(count) * stride > r.r.remaining())
        return out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        GenericBinding b;
        b.path = r.u32();
        b.attribute = r.u32();
        r.skip(ptr_size);
        b.type_id = wide_type ? r.i32() : static_cast<int32_t>(r.get<uint16_t>());
        (void)r.byte(); // customType
        b.is_pptr = r.byte();
        if (has_int)
            b.is_int = r.byte();
        if (has_ref)
            b.is_ref = r.byte();
        if (has_meta)
            r.skip(2);
        r.align(4);
        out.push_back(b);
    }
    return out;
}

std::vector<StreamedFrame> parse_streamed_frames(const std::vector<uint32_t> &words) {
    std::vector<StreamedFrame> frames;
    if (words.empty())
        return frames;
    std::vector<std::byte> raw(words.size() * 4);
    for (size_t i = 0; i < words.size(); ++i) {
        uint8_t le[4];
        io::write_le(le, words[i]);
        std::memcpy(raw.data() + i * 4, le, 4);
    }
    Cursor r(raw, std::endian::little);
    while (r.r.remaining() >= 8) {
        StreamedFrame fr;
        fr.time = r.get<float>();
        const int32_t num_keys = r.i32();
        if (num_keys < 0 || uint64_t(num_keys) * 20u > r.r.remaining())
            break;
        fr.keys.reserve(static_cast<size_t>(num_keys));
        for (int32_t k = 0; k < num_keys; ++k) {
            const int32_t idx = r.i32();
            (void)r.get<float>(); // c0
            (void)r.get<float>(); // c1
            (void)r.get<float>(); // c2
            const float val = r.get<float>();
            fr.keys.push_back({idx, val});
        }
        frames.push_back(std::move(fr));
    }
    return frames;
}

double unroll_angle(double prev, double cur) {
    return prev + std::remainder(cur - prev, 360.0);
}

std::vector<mesh::FbxKeyframeVec3> convert_quat_keys_to_euler(
    std::vector<std::pair<double, std::array<double, 4>>> quats) {
    std::vector<mesh::FbxKeyframeVec3> out;
    if (quats.empty())
        return out;
    std::stable_sort(quats.begin(), quats.end(),
                     [](const auto &a, const auto &b) { return a.first < b.first; });
    out.reserve(quats.size());
    std::array<double, 4> prev_q{0, 0, 0, 1};
    std::array<double, 3> prev_e{0, 0, 0};
    bool has_prev = false;
    for (const auto &[t, raw_q] : quats) {
        if (!std::isfinite(t))
            continue;
        auto q = raw_q;
        if (!std::isfinite(q[0]) || !std::isfinite(q[1]) || !std::isfinite(q[2]) ||
            !std::isfinite(q[3]))
            continue;
        const double len = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (len < 1e-8)
            continue;
        for (double &c : q)
            c /= len;
        if (has_prev) {
            const double dot = q[0] * prev_q[0] + q[1] * prev_q[1] + q[2] * prev_q[2] +
                               q[3] * prev_q[3];
            if (dot < 0.0)
                for (double &c : q)
                    c = -c;
        }
        auto e = mesh::FbxExporter::quat_to_euler_xyz_deg(q);
        if (has_prev) {
            e[0] = unroll_angle(prev_e[0], e[0]);
            e[1] = unroll_angle(prev_e[1], e[1]);
            e[2] = unroll_angle(prev_e[2], e[2]);
        }
        prev_q = q;
        prev_e = e;
        has_prev = true;
        out.push_back({t, e});
    }
    return out;
}

std::vector<mesh::FbxKeyframeVec3> unroll_euler_keys(std::vector<mesh::FbxKeyframeVec3> keys) {
    if (keys.empty())
        return keys;
    std::stable_sort(keys.begin(), keys.end(),
                     [](const auto &a, const auto &b) { return a.time < b.time; });
    for (size_t i = 1; i < keys.size(); ++i) {
        keys[i].value[0] = unroll_angle(keys[i - 1].value[0], keys[i].value[0]);
        keys[i].value[1] = unroll_angle(keys[i - 1].value[1], keys[i].value[1]);
        keys[i].value[2] = unroll_angle(keys[i - 1].value[2], keys[i].value[2]);
    }
    return keys;
}

} // namespace

std::vector<uint32_t> AnimationDecoder::extract_bone_hashes(const ObjectReader &reader) {
    std::vector<uint32_t> hashes;
    const auto &file = reader.file();
    auto tree = file.tree(reader.info());
    if (!tree || tree->nodes.empty())
        return hashes;
    auto fields = TypeTreeSerializer::fields(*tree, reader.reader());
    if (!fields)
        return hashes;
    Bytes bindings_data;
    for (const auto &f : *fields) {
        if (f.name == "genericBindings" && f.level == 2) {
            bindings_data = f.data;
            break;
        }
    }
    auto bindings = parse_bindings(bindings_data, file);
    std::unordered_set<uint32_t> seen;
    for (const auto &b : bindings) {
        if (b.type_id == 4 && seen.insert(b.path).second)
            hashes.push_back(b.path);
    }
    return hashes;
}

core::Result<DecodedAnimationClip> AnimationDecoder::decode(const ObjectReader &reader) {
    return checked([&]() -> DecodedAnimationClip {
        const auto &file = reader.file();
        const auto endian = file.header.endian;
        auto tree = file.tree(reader.info());
        require(tree && !tree->nodes.empty(), "AnimationClip TypeTree unavailable",
                ErrorCode::NotSupported);

        DecodedAnimationClip clip;
        bool legacy = false;
        double stop_time = 0.0;

        uint32_t streamed_curve_count = 0;
        uint32_t dense_frame_count = 0, dense_curve_count = 0;
        float dense_sample_rate = 30.0f, dense_begin_time = 0.0f;
        std::vector<uint32_t> streamed_words;
        std::vector<float> dense_samples;
        std::vector<float> constant_values;
        Bytes bindings_bytes;
        Bytes clip_bytes;

        const auto fields = take(TypeTreeSerializer::fields(*tree, reader.reader()));
        for (const auto &f : fields) {
            if (f.level == 1) {
                if (f.name == "m_Name") {
                    Cursor r(f.data, endian);
                    clip.name = r.aligned();
                } else if (f.name == "m_Legacy" && !f.data.empty()) {
                    Cursor r(f.data, endian);
                    legacy = r.byte() != 0;
                } else if (f.name == "m_SampleRate" && f.data.size() >= 4) {
                    Cursor r(f.data, endian);
                    const float sr = r.get<float>();
                    if (std::isfinite(sr) && sr > 0.0f)
                        clip.sample_rate = sr;
                }
            } else if (f.level == 2) {
                if (f.name == "m_StopTime" && f.data.size() >= 4) {
                    Cursor r(f.data, endian);
                    const float st = r.get<float>();
                    if (std::isfinite(st) && st >= 0.0f)
                        stop_time = st;
                } else if (f.name == "m_Clip") {
                    clip_bytes = f.data;
                } else if (f.name == "genericBindings") {
                    bindings_bytes = f.data;
                }
            }
        }

        clip.stop_time = stop_time;
        if (legacy || clip_bytes.empty()) {
            return clip;
        }

        // Parse OffsetPtr<Clip> (transparent wrapper): m_StreamedClip, m_DenseClip, m_ConstantClip
        {
            Cursor r(clip_bytes, endian);
            const auto &v = file.version;
            const bool split_curve_count =
                (v.at_least(2022, 3, 19) && !v.at_least(2023)) || v.at_least(2023, 2, 8);
            // m_StreamedClip
            if (r.r.remaining() >= 8) {
                const uint32_t word_count = r.u32();
                require(word_count <= 8000000 && uint64_t(word_count) * 4u <= r.r.remaining(),
                        "Truncated StreamedClip data");
                streamed_words.reserve(word_count);
                for (uint32_t i = 0; i < word_count; ++i)
                    streamed_words.push_back(r.u32());
                if (split_curve_count) {
                    streamed_curve_count = r.get<uint16_t>();
                    (void)r.get<uint16_t>(); // discreteCurveCount
                } else {
                    streamed_curve_count = r.u32();
                }
            }
            // m_DenseClip
            if (r.r.remaining() >= 20) {
                dense_frame_count = r.u32();
                dense_curve_count = r.u32();
                dense_sample_rate = r.get<float>();
                dense_begin_time = r.get<float>();
                const uint32_t sample_count = r.u32();
                require(sample_count <= 8000000 && uint64_t(sample_count) * 4u <= r.r.remaining(),
                        "Truncated DenseClip samples");
                dense_samples.reserve(sample_count);
                for (uint32_t i = 0; i < sample_count; ++i)
                    dense_samples.push_back(r.get<float>());
            }
            // m_ConstantClip
            if (r.r.remaining() >= 4) {
                const uint32_t const_count = r.u32();
                require(const_count <= 4000000 && uint64_t(const_count) * 4u <= r.r.remaining(),
                        "Truncated ConstantClip data");
                constant_values.reserve(const_count);
                for (uint32_t i = 0; i < const_count; ++i)
                    constant_values.push_back(r.get<float>());
            }
        }

        const auto bindings = parse_bindings(bindings_bytes, file);
        if (bindings.empty())
            return clip;

        std::vector<CurveSlot> slots;
        std::vector<size_t> binding_starts(bindings.size(), 0);
        for (size_t bi = 0; bi < bindings.size(); ++bi) {
            binding_starts[bi] = slots.size();
            const uint8_t arity = binding_arity(bindings[bi]);
            for (uint8_t c = 0; c < arity; ++c)
                slots.push_back({bi, c, arity});
        }

        std::unordered_map<uint32_t, size_t> bone_idx_by_hash;
        std::unordered_map<uint64_t, size_t> bs_idx_by_key;
        auto get_bone = [&](uint32_t path_hash) -> DecodedAnimationClip::BoneCurves & {
            auto [it, inserted] = bone_idx_by_hash.try_emplace(path_hash, clip.bones.size());
            if (inserted) {
                DecodedAnimationClip::BoneCurves bc;
                bc.path_hash = path_hash;
                clip.bones.push_back(std::move(bc));
            }
            return clip.bones[it->second];
        };
        auto get_bs = [&](uint32_t path_hash,
                          uint32_t attr_hash) -> DecodedAnimationClip::BlendShapeCurves & {
            const uint64_t key = (uint64_t(path_hash) << 32) | uint64_t(attr_hash);
            auto [it, inserted] = bs_idx_by_key.try_emplace(key, clip.blend_shapes.size());
            if (inserted) {
                DecodedAnimationClip::BlendShapeCurves bsc;
                bsc.path_hash = path_hash;
                bsc.attr_hash = attr_hash;
                clip.blend_shapes.push_back(std::move(bsc));
            }
            return clip.blend_shapes[it->second];
        };

        auto emit_binding = [&](size_t bi, double time, const float *vals) {
            const auto &b = bindings[bi];
            if (b.is_pptr || b.is_int || b.is_ref)
                return;
            if (!std::isfinite(time))
                return;
            if (b.type_id == 4) {
                auto &bc = get_bone(b.path);
                if (b.attribute == 1) {
                    if (std::isfinite(vals[0]) && std::isfinite(vals[1]) && std::isfinite(vals[2]))
                        bc.translations.push_back({time, {-vals[0], vals[1], vals[2]}});
                } else if (b.attribute == 2) {
                    if (std::isfinite(vals[0]) && std::isfinite(vals[1]) &&
                        std::isfinite(vals[2]) && std::isfinite(vals[3]))
                        bc.rotations_quat.push_back(
                            {time, {vals[0], -vals[1], -vals[2], vals[3]}});
                } else if (b.attribute == 3) {
                    if (std::isfinite(vals[0]) && std::isfinite(vals[1]) && std::isfinite(vals[2]))
                        bc.scales.push_back({time, {vals[0], vals[1], vals[2]}});
                } else if (b.attribute == 4) {
                    if (std::isfinite(vals[0]) && std::isfinite(vals[1]) && std::isfinite(vals[2]))
                        bc.rotations_euler.push_back({time, {vals[0], -vals[1], -vals[2]}});
                }
            } else if (b.type_id == 137) {
                if (std::isfinite(vals[0]))
                    get_bs(b.path, b.attribute).weights.push_back({time, vals[0]});
            }
            clip.stop_time = std::max(clip.stop_time, time);
        };

        // 1. StreamedClip
        if (!streamed_words.empty() && streamed_curve_count > 0) {
            const auto frames = parse_streamed_frames(streamed_words);
            std::vector<float> cur(slots.size(), 0.0f);
            std::vector<uint8_t> has_val(slots.size(), 0);
            for (size_t fi = 0; fi < frames.size(); ++fi) {
                const auto &fr = frames[fi];
                for (const auto &k : fr.keys) {
                    if (k.index >= 0 && static_cast<size_t>(k.index) < cur.size()) {
                        cur[size_t(k.index)] = k.value;
                        has_val[size_t(k.index)] = 1;
                    }
                }
                const bool sentinel =
                    !std::isfinite(fr.time) || fr.time < -1.0e5f || fr.time > 1.0e5f;
                if (sentinel || fi == 0 || (frames.size() >= 2 && fi + 1 == frames.size() &&
                                            fr.time > static_cast<float>(stop_time) + 100.0f))
                    continue;
                std::unordered_set<size_t> touched;
                for (const auto &k : fr.keys) {
                    if (k.index >= 0 && static_cast<size_t>(k.index) < slots.size())
                        touched.insert(slots[size_t(k.index)].binding_idx);
                }
                for (size_t bi : touched) {
                    const size_t start = binding_starts[bi];
                    const uint8_t arity = binding_arity(bindings[bi]);
                    if (start + arity <= cur.size()) {
                        bool ok = true;
                        for (uint8_t c = 0; c < arity; ++c)
                            if (!has_val[start + c])
                                ok = false;
                        if (ok)
                            emit_binding(bi, fr.time, cur.data() + start);
                    }
                }
            }
        }

        // 2. DenseClip
        if (dense_frame_count > 0 && dense_curve_count > 0 && dense_sample_rate > 0.0f &&
            static_cast<uint64_t>(dense_frame_count) * dense_curve_count <= dense_samples.size()) {
            for (uint32_t fi = 0; fi < dense_frame_count; ++fi) {
                const double t = static_cast<double>(dense_begin_time) +
                                 static_cast<double>(fi) / static_cast<double>(dense_sample_rate);
                const size_t base = size_t(fi) * dense_curve_count;
                for (uint32_t ci = 0; ci < dense_curve_count;) {
                    const size_t global_idx = size_t(streamed_curve_count) + ci;
                    if (global_idx >= slots.size())
                        break;
                    const auto slot = slots[global_idx];
                    if (slot.component == 0 && ci + slot.arity <= dense_curve_count) {
                        emit_binding(slot.binding_idx, t, dense_samples.data() + base + ci);
                        ci += slot.arity;
                    } else {
                        ++ci;
                    }
                }
            }
        }

        // 3. ConstantClip
        if (!constant_values.empty()) {
            const size_t const_base = size_t(streamed_curve_count) + size_t(dense_curve_count);
            const double t_end = clip.stop_time > 0.0 ? clip.stop_time : 0.0;
            for (size_t ci = 0; ci < constant_values.size();) {
                const size_t global_idx = const_base + ci;
                if (global_idx >= slots.size())
                    break;
                const auto slot = slots[global_idx];
                if (slot.component == 0 && ci + slot.arity <= constant_values.size()) {
                    emit_binding(slot.binding_idx, 0.0, constant_values.data() + ci);
                    if (t_end > 0.0)
                        emit_binding(slot.binding_idx, t_end, constant_values.data() + ci);
                    ci += slot.arity;
                } else {
                    ++ci;
                }
            }
        }

        return clip;
    });
}

mesh::FbxAnimationClip AnimationDecoder::bind_to_scene(
    const DecodedAnimationClip &clip,
    const std::unordered_map<uint32_t, int> &hash_to_node,
    const std::unordered_map<std::string, int> &path_to_node,
    const std::unordered_map<uint32_t, std::pair<int, std::string>> &blendshape_hash_map) {
    mesh::FbxAnimationClip out;
    out.name = clip.name.empty() ? "Animation" : clip.name;
    out.sample_rate = clip.sample_rate > 0.0 ? clip.sample_rate : 30.0;
    out.duration = clip.stop_time;

    for (const auto &bc : clip.bones) {
        int node_idx = -1;
        if (!bc.path.empty()) {
            if (auto it = path_to_node.find(bc.path); it != path_to_node.end())
                node_idx = it->second;
            else if (auto hit = hash_to_node.find(unity_crc32(bc.path));
                     hit != hash_to_node.end())
                node_idx = hit->second;
        }
        if (node_idx < 0) {
            if (auto it = hash_to_node.find(bc.path_hash); it != hash_to_node.end())
                node_idx = it->second;
        }
        if (node_idx < 0)
            continue;

        mesh::FbxBoneTrack tr;
        tr.node_index = node_idx;
        tr.translations = bc.translations;
        if (!bc.rotations_quat.empty())
            tr.rotations_deg = convert_quat_keys_to_euler(bc.rotations_quat);
        else if (!bc.rotations_euler.empty())
            tr.rotations_deg = unroll_euler_keys(bc.rotations_euler);
        tr.scales = bc.scales;
        if (!tr.translations.empty() || !tr.rotations_deg.empty() || !tr.scales.empty())
            out.tracks.push_back(std::move(tr));
    }

    for (const auto &bsc : clip.blend_shapes) {
        if (bsc.weights.empty())
            continue;
        auto it = blendshape_hash_map.find(bsc.attr_hash);
        if (it == blendshape_hash_map.end())
            continue;
        mesh::FbxBlendShapeTrack tr;
        tr.mesh_index = it->second.first;
        tr.channel_name = it->second.second;
        tr.weights = bsc.weights;
        out.blend_shapes.push_back(std::move(tr));
    }

    return out;
}

} // namespace assetstudio::exporter
