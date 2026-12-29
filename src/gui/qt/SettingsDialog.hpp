#pragma once
#include "gui/core/AppSettings.hpp"
#include "Translation.hpp"
#include <QDialog>

namespace assetstudio::gui {
class SettingsDialog final : public QDialog {
    AppSettings value_;
  public:
    SettingsDialog(const Localization &, AppSettings, QWidget *);
    const AppSettings &settings() const { return value_; }
};
}
