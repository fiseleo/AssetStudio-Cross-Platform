add_executable(gui_core_tests gui_core_test.cpp)
target_link_libraries(gui_core_tests PRIVATE
    assetstudio::gui_core
    GTest::gtest_main
)
target_compile_definitions(gui_core_tests PRIVATE
    ASSETSTUDIO_I18N_DIR="${PROJECT_SOURCE_DIR}/resources/i18n"
)
assetstudio_warnings(gui_core_tests)
assetstudio_sanitizers(gui_core_tests)
gtest_discover_tests(gui_core_tests)

if(ASSETSTUDIO_HAS_GUI)
    add_executable(gui_qt_tests
        qt_gui_test.cpp
        ${PROJECT_SOURCE_DIR}/src/gui/qt/MainWindow.cpp
        ${PROJECT_SOURCE_DIR}/src/gui/qt/ThemeManager.cpp
        ${PROJECT_SOURCE_DIR}/src/gui/qt/AssetTableModel.cpp
        ${PROJECT_SOURCE_DIR}/src/gui/qt/SceneTreeModel.cpp
        ${PROJECT_SOURCE_DIR}/src/gui/qt/PreviewWidget.cpp
        ${PROJECT_SOURCE_DIR}/src/gui/qt/InspectorWidget.cpp
        ${PROJECT_SOURCE_DIR}/src/gui/qt/TypeTreeWidget.cpp
        ${PROJECT_SOURCE_DIR}/src/gui/qt/DumpViewerWidget.cpp
        ${PROJECT_SOURCE_DIR}/src/gui/qt/ExportDialog.cpp
        ${PROJECT_SOURCE_DIR}/src/gui/qt/TaskManagerWidget.cpp
        ${PROJECT_SOURCE_DIR}/src/gui/qt/LogViewerWidget.cpp
        ${PROJECT_SOURCE_DIR}/src/gui/qt/SettingsDialog.cpp
    )
    set_target_properties(gui_qt_tests PROPERTIES
        AUTOMOC ON
        AUTOUIC ON
        AUTORCC ON
    )
    target_compile_definitions(gui_qt_tests PRIVATE
        ASSETSTUDIO_HAS_GUI=1
        ASSETSTUDIO_I18N_DIR="${PROJECT_SOURCE_DIR}/resources/i18n"
    )
    target_link_libraries(gui_qt_tests PRIVATE
        Qt6::Core
        Qt6::Gui
        Qt6::Widgets
        Qt6::Test
        assetstudio::gui_core
        assetstudio::renderer_core
        GTest::gtest
    )
    if(TARGET assetstudio::renderer_vulkan)
        target_link_libraries(gui_qt_tests PRIVATE assetstudio::renderer_vulkan)
        target_compile_definitions(gui_qt_tests PRIVATE ASSETSTUDIO_HAS_VULKAN_RENDERER=1)
    endif()
    assetstudio_warnings(gui_qt_tests)
    assetstudio_sanitizers(gui_qt_tests)
    add_test(NAME gui_qt_tests COMMAND gui_qt_tests)
    set_tests_properties(gui_qt_tests PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    )
endif()
