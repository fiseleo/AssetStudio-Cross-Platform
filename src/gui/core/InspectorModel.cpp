#include "InspectorModel.hpp"
#include "shader/ShaderInspector.hpp"
#include <iomanip>
#include <sstream>

namespace assetstudio::gui {
core::Result<std::string> InspectorModel::hex_page(unity::AssetDatabase &db, const unity::AssetRecord &a,
                                                    size_t offset, size_t count) {
    if (offset > a.serialized_size || a.file_offset > UINT64_MAX - offset)
        return std::unexpected(core::Error{core::ErrorCode::BoundsError, "Invalid offset"});
    auto file = db.source_file(a.asset_id);
    if (!file)
        return std::unexpected(file.error());
    auto bytes = (*file)->source.read_range(a.file_offset + offset, std::min(count, a.serialized_size - offset));
    if (!bytes)
        return std::unexpected(bytes.error());
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (size_t i = 0; i < bytes->size(); i += 16) {
        out << std::setw(8) << offset + i << "  ";
        std::string ascii;
        for (size_t j = 0; j < 16; ++j) {
            if (i + j >= bytes->size()) {
                out << "   ";
                continue;
            }
            auto b = std::to_integer<unsigned>((*bytes)[i + j]);
            out << std::setw(2) << b << ' ';
            ascii += b >= 32 && b < 127 ? char(b) : '.';
        }
        out << ' ' << ascii << '\n';
    }
    return out.str();
}

InspectorModel InspectorModel::build(const unity::AssetRecord &a, unity::AssetDatabase *db) {
    using Json = nlohmann::json;
    InspectorModel model;
    auto format = [](const Json &value, int indent = -1) {
        return value.dump(indent, ' ', false, Json::error_handler_t::replace);
    };
    auto rows = [&](const Json &values) {
        for (auto &[key, value] : values.items()) {
            auto text = value.is_structured() ? "[" + std::to_string(value.size()) + "]" :
                        value.is_string() ? value.get<std::string>() : format(value);
            model.properties.push_back({key, std::move(text)});
        }
    };
    Json data = a;
    rows(data);
    if (db) {
        auto raw = hex_page(*db, a);
        if (raw)
            model.hex = std::move(*raw);
        else
            model.diagnostic = raw.error().message;
        auto object = db->object(a.asset_id);
        if (object) {
            auto &obj = **object;
            auto &reader = obj.reader;
            if (auto tree = reader.file().tree(reader.info())) {
                std::vector<size_t> stack;
                for (auto &field : tree->nodes) {
                    while (stack.size() > field.level)
                        stack.pop_back();
                    model.tree.push_back({field, stack.empty() ? SIZE_MAX : stack.back()});
                    stack.push_back(model.tree.size() - 1);
                }
            }
            auto dump = obj.dump();
            if (dump) {
                rows(*dump);
                data["object"] = std::move(*dump);
            } else
                model.diagnostic = dump.error().message;
            if (auto t = std::get_if<unity::Texture2D>(&obj.value))
                rows({{"width", t->width}, {"height", t->height}, {"format", t->format}, {"mips", t->mip_count}});
            if (auto m = std::get_if<unity::Mesh>(&obj.value))
                rows({{"vertices", m->vertex_count}, {"submeshes", m->sub_mesh_count}});
            if (auto clip = std::get_if<unity::AudioClip>(&obj.value))
                rows({{"channels", clip->channels}, {"frequency", clip->frequency}, {"seconds", clip->length}});
            if (auto shader = std::get_if<unity::Shader>(&obj.value))
                if (auto info = shader::ShaderInspector::inspect(*shader))
                    data["shader"] = std::move(*info);
        } else
            model.diagnostic = object.error().message;
    }
    model.json = format(data, 2);
    return model;
}
}
