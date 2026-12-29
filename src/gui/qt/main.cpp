#include "MainWindow.hpp"
#include "ThemeManager.hpp"
#include "core/Logging.hpp"
#include <QApplication>
#include <QStandardPaths>

int main(int argc, char **argv) {
    using namespace assetstudio::gui;
    QApplication app(argc, argv);
    app.setApplicationName("AssetStudio");
    assetstudio::core::logging::init();
    auto config = native_path(QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)) / "settings.json";
    auto settings = AppSettings::load(config).value_or(AppSettings{});
    auto catalogs = native_path(app.applicationDirPath()) / "../share/assetstudio/i18n";
    Localization language;
    if (!language.load(catalogs, settings.language)) {
        catalogs = ASSETSTUDIO_CATALOG_DIR;
        if (!language.load(catalogs, settings.language))
            qWarning("AssetStudio translation catalogs unavailable");
    }
    ThemeManager::apply(settings.theme);
    MainWindow window(settings, std::move(language), catalogs, config);
    window.show();
    window.open(app.arguments().mid(1));
    return app.exec();
}
