#include "ObjectBase.hpp"
#include "unity/Parse.hpp"
namespace assetstudio::unity {
using namespace detail;
ObjectReader::ObjectReader(std::shared_ptr<const SerializedFile> file,
                           std::shared_ptr<const PooledBuffer> data, ObjectInfo info)
    : file_(std::move(file)), bytes_(std::move(data)), info_(info) {}
Result<ObjectReader> ObjectReader::open(std::shared_ptr<const SerializedFile> file, size_t index,
                                        BufferPool &pool) {
    return checked([&] {
        require(file && index < file->objects.size(), "Invalid object index", ErrorCode::BoundsError);
        auto &info = file->objects[index];
        require(info.byte_size <= compression::default_limit, "Object too large",
                ErrorCode::LimitExceeded);
        auto buffer = std::make_shared<PooledBuffer>(take(pool.acquire(info.byte_size)));
        auto dest = buffer->span();
        for (size_t pos = 0; pos < dest.size();) {
            auto length = std::min<size_t>(dest.size() - pos, 1 << 20);
            auto bytes = take(file->source.read_range(info.byte_start + pos, length));
            std::ranges::copy(bytes, dest.subspan(pos, length).begin());
            pos += length;
        }
        return ObjectReader(file, buffer, info);
    });
}
Result<nlohmann::json> ObjectReader::dump(size_t depth) const {
    auto tree = file_->tree(info_);
    if (tree && !tree->nodes.empty())
        return TypeTreeSerializer::dump(*tree, reader(), depth, file_->ref_types);
    return checked([&] {
        return nlohmann::json{
            {"note", file_->enable_type_tree ? "TypeTree unavailable" : "TypeTree disabled"},
            {"class_id", info_.class_id},
            {"path_id", info_.path_id},
            {"size", info_.byte_size}};
    });
}
} // namespace assetstudio::unity
