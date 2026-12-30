#pragma once
#include "gui/core/AppSettings.hpp"
#include "Translation.hpp"
#include <QDialog>
class QLineEdit;

namespace assetstudio::gui {
class ExportDialog final : public QDialog {
    QLineEdit *directory_;
    AppSettings settings_;
    std::string format_;
    bool selected_ = false;
  public:
    ExportDialog(const Localization &, AppSettings, size_t selectionCount, QWidget *);
    bool selectedOnly() const { return selected_; }
    const AppSettings &settings() const { return settings_; }
    exporter::ExportOptions options() const;
};
}
