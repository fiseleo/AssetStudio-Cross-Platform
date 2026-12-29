#pragma once
#include "gui/core/Localization.hpp"
#include <QString>

namespace assetstudio::gui {
inline QString qtext(const Localization &l, std::string_view key, const Localization::Arguments &args = {}) {
    return QString::fromStdString(l.text(key, args));
}
inline std::filesystem::path native_path(const QString &s) {
#ifdef _WIN32
    return s.toStdWString();
#else
    return s.toStdString();
#endif
}
}
