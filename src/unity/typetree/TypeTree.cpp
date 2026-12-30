#include "TypeTree.hpp"
#include "unity/serialized/SerializedFile.hpp"
#include "unity/Parse.hpp"
#include "core/Logging.hpp"
#include <charconv>
#include <set>

namespace assetstudio::unity {
using namespace detail;
using Json = nlohmann::json;
namespace {
void charge(size_t &budget, size_t amount) {
    require(amount <= budget, "TypeTree allocation limit", ErrorCode::LimitExceeded);
    budget -= amount;
}
std::string resolve(Bytes strings, uint32_t id) {
    if (id & 0x80000000u) {
        switch (id & 0x7fffffffu) {
#include "CommonStrings.inc"
        default:
            return std::to_string(id & 0x7fffffffu);
        }
    }
    range(id, 1, strings.size());
    return Cursor(strings.subspan(id)).str();
}
void append(TypeTree &tree, TypeTreeNode node, size_t &budget) {
    require(node.level <= 64 &&
                (tree.nodes.empty() ? node.level == 0
                                    : node.level > 0 && node.level <= tree.nodes.back().level + 1),
            "Invalid TypeTree nesting");
    charge(budget, 2 * sizeof(TypeTreeNode) + node.name.size() + node.type.size());
    tree.nodes.push_back(std::move(node));
}
void legacy(Cursor &r, TypeTree &tree, uint32_t level, size_t &budget) {
    TypeTreeNode node;
    node.level = level;
    node.type = r.str();
    node.name = r.str();
    node.byte_size = r.i32();
    node.index = r.i32();
    node.flags = r.u32();
    node.version = r.u32();
    node.meta_flag = r.u32();
    append(tree, std::move(node), budget);
    for (auto n = r.count(26); n; --n)
        legacy(r, tree, level + 1, budget);
}
} // namespace
Result<TypeTree> TypeTree::parse(io::BinaryReader &input, uint32_t format, size_t &budget) {
    return checked([&] {
        Cursor r({});
        r.r = input;
        TypeTree tree;
        if (format < 12 && format != 10)
            legacy(r, tree, 0, budget);
        else {
            if (format >= 23) {
                auto magic = take(r.r.read_string(4));
                require(magic == "mhtt" || magic == "tthm", "Invalid TypeTree blob");
                if (magic == "tthm")
                    logging::warn("TypeTree uses reversed magic tthm");
                r.skip(4);
            }
            size_t stride = format >= 19 ? 32 : 24;
            auto count = r.count(stride);
            auto length = r.u32();
            auto strings = take(r.r.view(r.r.pos() + count * stride, length));
            for (uint32_t i = 0; i < count; ++i) {
                TypeTreeNode node;
                node.version = r.get<uint16_t>();
                node.level = r.byte();
                node.flags = r.byte();
                node.type = resolve(strings, r.u32());
                node.name = resolve(strings, r.u32());
                node.byte_size = r.i32();
                node.index = r.i32();
                node.meta_flag = r.u32();
                if (format >= 19)
                    node.reference = r.get<uint64_t>();
                append(tree, std::move(node), budget);
            }
            r.skip(length);
            bool hashes = format >= 26;
            if (format >= 23 && !hashes && r.r.remaining() >= 4) {
                auto probe = r;
                hashes = r.r.remaining() == 4 + 16ull * probe.u32();
            }
            if (hashes)
                for (auto n = r.count(16); n; --n) {
                    charge(budget, 32);
                    tree.references.push_back(r.hash());
                }
        }
        input = r.r;
        return tree;
    });
}
VoidResult TypeTree::expand(const std::map<Hash128, TypeTree> &shared, size_t &budget) {
    return checked([&] {
        TypeTree out;
        std::set<Hash128> active;
        auto visit = [&](auto &self, const TypeTree &tree, size_t root) -> void {
            const bool splice = !active.empty();
            const auto base = splice ? out.nodes[root].level : 0;
            for (size_t i = 0; i < tree.nodes.size(); ++i) {
                const auto &node = tree.nodes[i];
                size_t index = root;
                if (splice && i == 0) {
                    out.nodes[root].flags = node.flags & ~0x20u;
                } else {
                    index = out.nodes.size();
                    auto copy = node;
                    copy.level += base;
                    copy.index = static_cast<int32_t>(index);
                    append(out, std::move(copy), budget);
                }
                if (!(node.flags & 0x20))
                    continue;
                require(node.reference < tree.references.size(), "Invalid subtree index");
                const auto &hash = tree.references[node.reference];
                auto it = shared.find(hash);
                require(it != shared.end() && !it->second.nodes.empty(), "Missing shared subtree");
                require(active.size() < 64, "Shared subtree nesting limit");
                require(active.insert(hash).second, "Cyclic shared subtree");
                self(self, it->second, index);
                active.erase(hash);
                while (i + 1 < tree.nodes.size() && tree.nodes[i + 1].level > node.level)
                    ++i;
            }
        };
        visit(visit, *this, 0);
        *this = std::move(out);
    });
}
namespace {
// Walk the flat preorder representation. Metadata mode keeps byte ranges and
// skips primitive arrays without constructing one JSON value per element.
struct Walker {
    const std::vector<TypeTreeNode> &nodes;
    Cursor r;
    bool metadata;
    size_t depth, work = 1000000, memory = 64 << 20;
    std::vector<FieldView> views;
    std::span<const SerializedType> refs{};
    bool inside_reference = false, frame = false;
    struct ManagedType {
        std::string name, ns, assembly;
        bool terminus() const {
            return name == "Terminus" && ns == "UnityEngine.DMAT" && assembly == "FAKE_ASM";
        }
    };
    ManagedType type_name(Cursor &input) {
        ManagedType type{input.aligned(), input.aligned(), input.aligned()};
        charge(memory, 128 + type.name.size() + type.ns.size() + type.assembly.size());
        return type;
    }
    Json reference(const ManagedType &type, Cursor &data, size_t level) {
        if (type.name.empty() || type.terminus())
            return nullptr;
        require(!inside_reference && level <= std::min<size_t>(64, depth), "Invalid reference depth");
        for (auto &ref : refs) {
            require(work > 0, "Reference lookup limit");
            --work;
            if (ref.class_name != type.name || ref.name_space != type.ns ||
                ref.assembly != type.assembly || ref.tree.nodes.empty())
                continue;
            Walker child{ref.tree.nodes, data,   false, std::min<size_t>(64, depth) - level,
                         work,           memory, {},    {},
                         true,           false};
            auto result = child.read(0);
            data = child.r;
            work = child.work;
            memory = child.memory;
            return result;
        }
        throw Error{ErrorCode::NotFound, "Missing managed reference type"};
    }
    Json registry() {
        require(r.u32() == 3, "Invalid managed registry version");
        auto length = r.u32();
        Cursor data({});
        data.r = take(r.r.sub_reader(r.r.pos(), length));
        r.skip(length);
        std::vector<ManagedType> types;
        for (auto n = data.count(12, 65536); n; --n)
            types.push_back(type_name(data));
        auto count = data.count(16, 65536);
        auto table = data;
        data.skip(count * 16);
        Json entries = Json::array();
        while (count--) {
            auto rid = table.get<int64_t>();
            auto index = table.u32(), size = table.u32();
            Cursor item({});
            item.r = take(data.r.sub_reader(data.r.pos(), size));
            data.skip(size);
            ManagedType empty;
            auto &type = index < types.size() ? types[index] : empty;
            charge(memory, 1024 + type.name.size() + type.ns.size() + type.assembly.size());
            entries.push_back({{"rid", rid},
                               {"type", {{"class", type.name}, {"ns", type.ns}, {"asm", type.assembly}}},
                               {"data", reference(type, item, 4)}});
        }
        return {{"version", 3}, {"RefIds", std::move(entries)}};
    }
    size_t end(size_t index) const {
        auto next = index + 1;
        while (next < nodes.size() && nodes[next].level > nodes[index].level)
            ++next;
        return next;
    }
    Json scalar(const TypeTreeNode &n) {
        auto &t = n.type;
        if (t == "bool")
            return r.boolean();
        if (t == "SInt8")
            return r.get<int8_t>();
        if (t == "UInt8" || t == "char" || t == "unsigned char")
            return r.byte();
        if (t == "short" || t == "SInt16")
            return r.get<int16_t>();
        if (t == "unsigned short" || t == "UInt16")
            return r.get<uint16_t>();
        if (t == "int" || t == "SInt32" || t == "Type*")
            return r.i32();
        if (t == "unsigned int" || t == "UInt32")
            return r.u32();
        if (t == "float")
            return r.get<float>();
        if (t == "double")
            return r.get<double>();
        if (t == "SInt64" || t == "long long")
            return r.get<int64_t>();
        if (t == "UInt64" || t == "unsigned long long" || t == "FileSize")
            return r.get<uint64_t>();
        require(n.byte_size >= 0, "Unsupported variable TypeTree leaf", ErrorCode::NotSupported);
        auto b = r.bytes(static_cast<size_t>(n.byte_size));
        if (metadata)
            return nullptr;
        charge(memory, b.size());
        return Json::binary({reinterpret_cast<const uint8_t *>(b.data()),
                             reinterpret_cast<const uint8_t *>(b.data() + b.size())});
    }
    Json read(size_t i, bool capture = true) {
        auto &n = nodes[i];
        require(n.level <= depth && n.level <= 64 && work > 0, "TypeTree traversal limit",
                ErrorCode::LimitExceeded);
        --work;
        auto start = r.r.pos();
        auto stop = end(i);
        const bool is_scalar_leaf =
            (i + 1 == stop) && n.type != "string" && n.type != "TypelessData";
        charge(memory, is_scalar_leaf ? size_t{16} : (128 + n.name.size()));
        Json value;
        bool align = n.meta_flag & 0x4000;
        if (n.type == "string") {
            auto text = take(r.r.read_string(r.u32(), 16 << 20));
            if (!metadata) {
                charge(memory, text.size());
                value = text;
            }
            align = true;
        } else if (n.type == "TypelessData") {
            auto b = r.bytes(r.u32());
            if (!metadata) {
                charge(memory, b.size());
                value = Json::binary({reinterpret_cast<const uint8_t *>(b.data()),
                                      reinterpret_cast<const uint8_t *>(b.data() + b.size())});
            }
        } else if (n.type == "Array" || (i + 1 < stop && nodes[i + 1].type == "Array")) {
            size_t array = n.type == "Array" ? i : i + 1;
            require(array + 2 < stop, "Incomplete TypeTree array");
            align |= (nodes[array].meta_flag & 0x4000) != 0;
            auto count = r.u32();
            auto element = array + 2;
            auto &e = nodes[element];
            if (metadata && e.byte_size > 0 && end(element) == element + 1 && !(e.meta_flag & 0x4000)) {
                auto stride = static_cast<size_t>(e.byte_size);
                require(count <= r.r.remaining() / stride, "Truncated array");
                r.skip(count * stride);
            } else {
                require(count <= work, "Array traversal limit");
                if (!metadata)
                    value = Json::array();
                for (uint32_t k = 0; k < count; ++k) {
                    auto item = read(element, false);
                    if (!metadata)
                        value.push_back(std::move(item));
                }
            }
        } else if (i + 1 == stop)
            value = scalar(n);
        else {
            if (!metadata)
                value = Json::object();
            ManagedType managed;
            for (auto j = i + 1; j < stop; j = end(j)) {
                auto &child = nodes[j];
                if (inside_reference && child.type == "ManagedReferencesRegistry")
                    continue;
                if (frame && child.level == 1 && (child.flags & 0x10)) {
                    value["references"] = registry();
                    frame = false;
                }
                if (!metadata && n.type == "ManagedReferencesRegistry" &&
                    child.type == "ReferencedObject") {
                    auto &ids = value["RefIds"];
                    for (;;) {
                        auto peek = r;
                        bool last = type_name(peek).terminus();
                        ids.push_back(read(j, false));
                        if (last)
                            break;
                    }
                    continue;
                }
                if (!metadata && child.type == "ReferencedManagedType") {
                    auto peek = r;
                    managed = type_name(peek);
                }
                if (!metadata && child.type == "ReferencedObjectData") {
                    value[child.name] = reference(managed, r, child.level);
                    continue;
                }
                auto field = read(j, capture);
                if (!metadata)
                    value[nodes[j].name] = std::move(field);
            }
        }
        if (align)
            r.align();
        if (metadata && capture)
            views.push_back({n.name, n.type, take(r.r.view(start, r.r.pos() - start)), n.level});
        return value;
    }
};
} // namespace
Result<Json> TypeTreeSerializer::dump(const TypeTree &tree, io::BinaryReader reader, size_t depth,
                                      std::span<const SerializedType> refs, size_t memory_limit) {
    return checked([&]() -> Json {
        if (tree.nodes.empty())
            return {{"note", "TypeTree unavailable"}, {"size", reader.remaining()}};
        Walker w{tree.nodes, Cursor({}), false, depth, 8000000, std::min<size_t>(memory_limit, 256u << 20), {}};
        w.r.r = reader;
        w.refs = refs;
        w.frame = std::ranges::any_of(tree.nodes, [](const auto &n) {
            return n.type == "managedReference" || n.type == "managedRefArrayItem";
        });
        return w.read(0);
    });
}
Result<std::vector<FieldView>> TypeTreeSerializer::fields(const TypeTree &tree, io::BinaryReader reader) {
    return checked([&] {
        require(!tree.nodes.empty(), "No TypeTree");
        Walker w{tree.nodes, Cursor({}), true, 64, 8000000, 256u << 20, {}};
        w.r.r = reader;
        w.read(0);
        return std::move(w.views);
    });
}
const Json *TypeTreeSerializer::lookup(const Json &root, std::string_view path) {
    auto *p = &root;
    while (!path.empty()) {
        auto end = path.find_first_of("./");
        auto key = path.substr(0, end);
        if (key.empty())
            return nullptr;
        if (p->is_array()) {
            size_t i = 0;
            auto [last, err] = std::from_chars(key.data(), key.data() + key.size(), i);
            if (err != std::errc{} || last != key.data() + key.size() || i >= p->size())
                return nullptr;
            p = &(*p)[i];
        } else if (p->is_object()) {
            auto it = p->find(key);
            if (it == p->end())
                return nullptr;
            p = &*it;
        } else
            return nullptr;
        if (end == path.npos)
            break;
        path.remove_prefix(end + 1);
    }
    return p;
}
} // namespace assetstudio::unity
