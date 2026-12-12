cmake_minimum_required(VERSION 3.24)

project(SC2DataHelper VERSION 4.0.0 LANGUAGES CXX)

# Keep the machine-readable version separate from the display label.
# Consumers that compare versions must use SC2DH_VERSION_NUMBER, which remains
# a valid QVersionNumber / installer / release-tag value.
set(SC2DH_VERSION_NUMBER "${PROJECT_VERSION}")
set(SC2DH_VERSION_LABEL "4.0 Beta 4")
set(SC2DH_GUI_TITLE "StarCraft-II-Data-Helper ${SC2DH_VERSION_LABEL}")

function(sc2dh_apply_version_definitions target)
    target_compile_definitions(${target} PRIVATE
        SC2DH_VERSION_NUMBER=\"${SC2DH_VERSION_NUMBER}\"
        SC2DH_VERSION_LABEL=\"${SC2DH_VERSION_LABEL}\"
        SC2DH_GUI_TITLE=\"${SC2DH_GUI_TITLE}\"
    )
endfunction()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets OpenGLWidgets Test Concurrent Network LinguistTools)

set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_BENCH OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/spdlog EXCLUDE_FROM_ALL)

set(PUGIXML_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(PUGIXML_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(PUGIXML_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/pugixml EXCLUDE_FROM_ALL)

set(STORM_SKIP_INSTALL ON CACHE BOOL "" FORCE)
set(STORM_USE_BUNDLED_LIBRARIES ON CACHE BOOL "" FORCE)
set(STORM_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(STORM_UNICODE ON CACHE BOOL "" FORCE)
add_subdirectory(third_party/StormLib EXCLUDE_FROM_ALL)

add_library(nlohmann_json INTERFACE)
add_library(nlohmann_json::nlohmann_json ALIAS nlohmann_json)
target_include_directories(nlohmann_json INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann_json/include
)

qt_standard_project_setup()

add_executable(SC2DataHelper WIN32)

target_sources(SC2DataHelper PRIVATE
    src/main.cpp
    src/app/MainWindow.h
    src/app/MainWindow.cpp
    src/app/MainWindowAnalysisController.h
    src/app/MainWindowAnalysisController.cpp
    src/app/MainWindowSettings.h
    src/app/MainWindowSettings.cpp
    src/app/MainWindowStartup.h
    src/app/MainWindowStartup.cpp
    src/app/UpdateChecker.h
    src/app/UpdateChecker.cpp
    src/app/MainWindowUiBuilder.h
    src/app/MainWindowUiBuilder.cpp
    src/app/MainWindowUiSupport.h
    src/app/MainWindowUiSupport.cpp
    src/app/ModalBackdrop.h
    src/app/ModalBackdrop.cpp
    src/app/OptimizationWizardController.h
    src/app/OptimizationWizardController.cpp
    src/app/Sc2FileDialogs.h
    src/app/Sc2FileDialogs.cpp
    src/app/Sc2MessageDialog.h
    src/app/Sc2MessageDialog.cpp
    src/app/SourceSelectionController.h
    src/app/SourceSelectionController.cpp
    src/app/AudioManager.h
    src/app/AudioManager.cpp
    src/app/AppSettings.h
    src/app/AppSettings.cpp
    src/app/TranslationManager.h
    src/app/TranslationManager.cpp
    src/app/ThemeManager.h
    src/app/ThemeManager.cpp
    src/core/Sc2Archive.h
    src/core/Sc2Archive.cpp
    src/core/ArchiveCompressionService.h
    src/core/ArchiveCompressionService.cpp
    src/core/M3Model.h
    src/core/M3ModelParser.h
    src/core/M3ModelParser.cpp
    src/core/M3MaterialResolver.h
    src/core/M3MaterialResolver.cpp
    src/core/M3AnimationPlayer.h
    src/core/M3AnimationPlayer.cpp
    src/core/XmlLoader.h
    src/core/XmlLoader.cpp
    src/core/DataNode.h
    src/core/CatalogProtection.h
    src/core/CatalogEnumRepair.h
    src/core/CatalogEnumRepair.cpp
    src/core/CatalogLinkSchema.h
    src/core/CatalogLinkSchema.cpp
    src/core/ArchiveReferenceRewriter.h
    src/core/ArchiveReferenceRewriter.cpp
    src/core/AnalysisModels.h
    src/core/AnalysisModels.cpp
    src/core/ModkitMcpClient.h
    src/core/ModkitMcpClient.cpp
    src/core/AnalysisIndex.h
    src/core/AnalysisIndex.cpp
    src/core/ScannedFileReader.h
    src/core/ScannedFileReader.cpp
    src/core/AssetFileRules.h
    src/core/AssetFileRules.cpp
    src/core/AssetReferenceScanner.h
    src/core/AssetReferenceScanner.cpp
    src/core/UnifiedReferenceIndex.h
    src/core/UnifiedReferenceIndex.cpp
    src/core/AssetOptimizationAnalyzer.h
    src/core/AssetOptimizationAnalyzer.cpp
    src/core/DependencyUsageReport.h
    src/core/DependencyUsageReport.cpp
    src/core/MapPerformanceAnalyzer.h
    src/core/MapPerformanceAnalyzer.cpp
    src/core/TriggerPerformanceAnalyzer.h
    src/core/TriggerPerformanceAnalyzer.cpp
    src/core/DecorationStreamingPlanner.h
    src/core/DecorationStreamingPlanner.cpp
    src/core/MapRegionRepository.h
    src/core/MapRegionRepository.cpp
    src/core/MapPreviewData.h
    src/core/MapPreviewData.cpp
    src/core/DecorationMapCopyService.h
    src/core/DecorationMapCopyService.cpp
    src/core/DecorationGuiActionBuilder.cpp
    src/core/XmlCleanupUtils.h
    src/core/XmlCleanupUtils.cpp
    src/core/SemanticDuplicateAnalyzer.h
    src/core/SemanticDuplicateAnalyzer.cpp
    src/core/FolderAnalyzer.h
    src/core/FolderAnalyzer.cpp
    src/core/ReferenceGraph.h
    src/core/ReferenceGraph.cpp
    src/core/DuplicateFinder.h
    src/core/DuplicateFinder.cpp
    src/core/UnusedFinder.h
    src/core/UnusedFinder.cpp
    src/core/XmlFormatter.h
    src/core/XmlFormatter.cpp
    src/core/BackupManager.h
    src/core/BackupManager.cpp
    src/core/MergeService.h
    src/core/MergeService.cpp
    src/core/UnitFamilyDetector.h
    src/core/UnitFamilyDetector.cpp
    src/core/FamilyLayout.cpp
    src/core/DataCollectionScalePolicy.h
    src/core/ExternalConsumerSafetyPolicy.h
    src/core/StandardNamePlanner.h
    src/core/StandardNamePlanner.cpp
    src/core/ReferenceRenamer.h
    src/core/ReferenceRenamer.cpp
    src/core/DataCollectionAliasMapper.h
    src/core/DataCollectionAliasMapper.cpp
    src/core/DataCollectionPreservation.h
    src/core/DataCollectionPreservation.cpp
    src/core/DataCollectionUnitBuilder.h
    src/core/DataCollectionUnitBuilder.cpp
    src/core/DeepCleanupService.h
    src/core/DeepCleanupService.cpp
    src/core/M3ModelParser.cpp
    src/core/ConfigManager.h
    src/core/ConfigManager.cpp
    src/ui/OverviewPage.h
    src/ui/OverviewPage.cpp
    src/ui/AnalysisProgressDialog.h
    src/ui/AnalysisProgressDialog.cpp
    src/ui/ObjectInspectorWidget.h
    src/ui/ObjectInspectorWidget.cpp
    src/ui/DependenciesPage.h
    src/ui/DependenciesPage.cpp
    src/ui/GraphPage.h
    src/ui/GraphPage.cpp
    src/ui/MapPerformancePage.h
    src/ui/MapPerformancePage.cpp
    src/ui/PropertiesPage.h
    src/ui/PropertiesPage.cpp
    src/ui/DataCollectionPage.h
    src/ui/DataCollectionPage.cpp
    src/ui/RenameIdsPage.h
    src/ui/RenameIdsPage.cpp
    src/ui/UnusedPage.h
    src/ui/UnusedPage.cpp
    src/ui/DuplicatesPage.h
    src/ui/DuplicatesPage.cpp
    src/ui/FormatterPage.h
    src/ui/FormatterPage.cpp
    src/ui/M3PreviewWidget.h
    src/ui/M3PreviewWidget.cpp
    src/ui/LogPanel.h
    src/ui/LogPanel.cpp
    src/ui/XmlSourcePage.h
    src/ui/XmlSourcePage.cpp
    src/ui/ObjectTableModel.h
    src/ui/ObjectTableModel.cpp
    src/ui/ObjectFilterProxyModel.h
    src/ui/ObjectFilterProxyModel.cpp
    resources/resources.qrc
)

set(SC2DH_TS_FILES
    translations/SC2DataHelper_ru_RU.ts
    translations/SC2DataHelper_de_DE.ts
    translations/SC2DataHelper_es_MX.ts
    translations/SC2DataHelper_es_ES.ts
    translations/SC2DataHelper_fr_FR.ts
    translations/SC2DataHelper_it_IT.ts
    translations/SC2DataHelper_pl_PL.ts
    translations/SC2DataHelper_pt_BR.ts
    translations/SC2DataHelper_ko_KR.ts
    translations/SC2DataHelper_zh_CN.ts
    translations/SC2DataHelper_zh_TW.ts
)

qt_add_lrelease(SC2DataHelper
    TS_FILES ${SC2DH_TS_FILES}
    QM_FILES_OUTPUT_VARIABLE SC2DH_QM_FILES
)

# DynamicUI is TranslationManager's context for generic widgets and values
# created outside a dedicated QObject::tr() context.  The catalog is generated
# only for the explicit lupdate target; normal application builds do not write
# source or translation files.
find_package(Python3 QUIET COMPONENTS Interpreter)
if (Python3_Interpreter_FOUND)
    set(SC2DH_DYNAMIC_UI_CATALOG "${CMAKE_CURRENT_BINARY_DIR}/generated/DynamicUI_catalog.cpp")
    file(GLOB_RECURSE SC2DH_DYNAMIC_UI_CATALOG_INPUTS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
    )
    add_custom_command(
        OUTPUT "${SC2DH_DYNAMIC_UI_CATALOG}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate_dynamic_ui_catalog.py"
                --source-root "${CMAKE_CURRENT_SOURCE_DIR}/src"
                --output "${SC2DH_DYNAMIC_UI_CATALOG}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate_dynamic_ui_catalog.py"
                ${SC2DH_DYNAMIC_UI_CATALOG_INPUTS}
        VERBATIM
    )
    add_custom_target(SC2DHGenerateDynamicUICatalog DEPENDS "${SC2DH_DYNAMIC_UI_CATALOG}")
    qt_add_lupdate(
        SOURCE_TARGETS SC2DataHelper
        TS_FILES ${SC2DH_TS_FILES}
        SOURCES "${SC2DH_DYNAMIC_UI_CATALOG}"
        LUPDATE_TARGET SC2DataHelper_lupdate
    )
    add_dependencies(SC2DataHelper_lupdate SC2DHGenerateDynamicUICatalog)
else()
    message(STATUS "Python3 not found: DynamicUI translation catalog target is unavailable.")
endif()
foreach(SC2DH_QM_FILE IN LISTS SC2DH_QM_FILES)
    get_filename_component(SC2DH_QM_NAME "${SC2DH_QM_FILE}" NAME)
    set_source_files_properties("${SC2DH_QM_FILE}" PROPERTIES QT_RESOURCE_ALIAS "${SC2DH_QM_NAME}")
endforeach()
qt_add_resources(SC2DataHelper "app_translations"
    PREFIX "/i18n"
    FILES ${SC2DH_QM_FILES}
)

if (WIN32)
    target_sources(SC2DataHelper PRIVATE resources/app_icon.rc)
endif()

target_include_directories(SC2DataHelper PRIVATE src)

target_link_libraries(SC2DataHelper PRIVATE
    Qt6::Widgets
    Qt6::OpenGLWidgets
    Qt6::Concurrent
    Qt6::Network
    spdlog::spdlog_header_only
    pugixml
    StormLib::storm
    nlohmann_json::nlohmann_json
)

target_compile_definitions(SC2DataHelper PRIVATE SC2DH_USE_STORMLIB=1 UNICODE _UNICODE)
sc2dh_apply_version_definitions(SC2DataHelper)

if (WIN32)
    target_link_libraries(SC2DataHelper PRIVATE winmm)
endif()

set(SC2DH_HAVE_LIBZIP OFF)
if (TARGET libzip::zip)
    target_link_libraries(SC2DataHelper PRIVATE libzip::zip)
    target_compile_definitions(SC2DataHelper PRIVATE SC2DH_USE_LIBZIP=1)
    set(SC2DH_HAVE_LIBZIP ON)
else()
    find_path(LIBZIP_INCLUDE_DIR zip.h)
    find_library(LIBZIP_LIBRARY NAMES zip libzip)
    if (LIBZIP_INCLUDE_DIR AND LIBZIP_LIBRARY)
        target_include_directories(SC2DataHelper PRIVATE ${LIBZIP_INCLUDE_DIR})
        target_link_libraries(SC2DataHelper PRIVATE ${LIBZIP_LIBRARY})
        target_compile_definitions(SC2DataHelper PRIVATE SC2DH_USE_LIBZIP=1)
        set(SC2DH_HAVE_LIBZIP ON)
    endif()
endif()

set(SC2DH_RUNTIME_RESOURCES_DIR ${CMAKE_CURRENT_BINARY_DIR}/resources)
set(SC2DH_RUNTIME_SCRIPTS_DIR ${CMAKE_CURRENT_BINARY_DIR}/scripts)
file(MAKE_DIRECTORY "${SC2DH_RUNTIME_RESOURCES_DIR}/styles")
file(MAKE_DIRECTORY "${SC2DH_RUNTIME_RESOURCES_DIR}/config")
file(MAKE_DIRECTORY "${SC2DH_RUNTIME_SCRIPTS_DIR}")

configure_file(resources/styles/dark.qss "${SC2DH_RUNTIME_RESOURCES_DIR}/styles/dark.qss" COPYONLY)
configure_file(resources/catalog_link_schema.tsv "${SC2DH_RUNTIME_RESOURCES_DIR}/catalog_link_schema.tsv" COPYONLY)
configure_file(resources/gui_type_bindings.json "${SC2DH_RUNTIME_RESOURCES_DIR}/gui_type_bindings.json" COPYONLY)
configure_file(resources/catalog_type_index.json "${SC2DH_RUNTIME_RESOURCES_DIR}/catalog_type_index.json" COPYONLY)
configure_file(resources/catalogsData.xsd "${SC2DH_RUNTIME_RESOURCES_DIR}/catalogsData.xsd" COPYONLY)
configure_file(resources/config/rules.json "${SC2DH_RUNTIME_RESOURCES_DIR}/config/rules.json" COPYONLY)
configure_file(resources/config/whitelist.json "${SC2DH_RUNTIME_RESOURCES_DIR}/config/whitelist.json" COPYONLY)
configure_file(scripts/validate_sc2_catalogs.py "${SC2DH_RUNTIME_SCRIPTS_DIR}/validate_sc2_catalogs.py" COPYONLY)

install(TARGETS SC2DataHelper)

enable_testing()

add_executable(SC2DataHelperTests
    tests/test_core.cpp
    src/app/AppSettings.cpp
    src/app/TranslationManager.cpp
    src/core/AnalysisModels.cpp
    src/core/AnalysisIndex.cpp
    src/core/ScannedFileReader.cpp
    src/core/AssetFileRules.cpp
    src/core/AssetReferenceScanner.cpp
    src/core/UnifiedReferenceIndex.cpp
    src/core/AssetOptimizationAnalyzer.cpp
    src/core/DependencyUsageReport.cpp
    src/core/MapPerformanceAnalyzer.cpp
    src/core/TriggerPerformanceAnalyzer.cpp
    src/core/DecorationStreamingPlanner.cpp
    src/core/MapRegionRepository.cpp
    src/core/MapPreviewData.cpp
    src/core/DecorationMapCopyService.cpp
    src/core/DecorationGuiActionBuilder.cpp
    src/core/XmlCleanupUtils.cpp
    src/core/SemanticDuplicateAnalyzer.cpp
    src/core/CatalogEnumRepair.cpp
    src/core/CatalogLinkSchema.cpp
    src/core/ArchiveReferenceRewriter.cpp
    src/core/FolderAnalyzer.cpp
    src/core/BackupManager.cpp
    src/core/Sc2Archive.cpp
    src/core/ArchiveCompressionService.cpp
    src/core/XmlLoader.cpp
    src/core/DuplicateFinder.cpp
    src/core/MergeService.cpp
    src/core/UnitFamilyDetector.cpp
    src/core/FamilyLayout.cpp
    src/core/StandardNamePlanner.cpp
    src/core/ReferenceRenamer.cpp
    src/core/DataCollectionAliasMapper.cpp
    src/core/DataCollectionPreservation.cpp
    src/core/DataCollectionUnitBuilder.cpp
    src/core/DeepCleanupService.cpp
    src/core/M3ModelParser.cpp
    src/ui/ObjectTableModel.cpp
    src/ui/ObjectFilterProxyModel.cpp
    src/ui/UnusedPage.cpp
)

target_include_directories(SC2DataHelperTests PRIVATE src)
target_link_libraries(SC2DataHelperTests PRIVATE
    Qt6::Test
    Qt6::Widgets
    pugixml
    StormLib::storm
    nlohmann_json::nlohmann_json
)

target_compile_definitions(SC2DataHelperTests PRIVATE SC2DH_USE_STORMLIB=1 UNICODE _UNICODE)

if (SC2DH_HAVE_LIBZIP)
    target_compile_definitions(SC2DataHelperTests PRIVATE SC2DH_USE_LIBZIP=1)
    if (TARGET libzip::zip)
        target_link_libraries(SC2DataHelperTests PRIVATE libzip::zip)
    else()
        target_link_libraries(SC2DataHelperTests PRIVATE ${LIBZIP_LIBRARY})
        target_include_directories(SC2DataHelperTests PRIVATE ${LIBZIP_INCLUDE_DIR})
    endif()
endif()

add_test(NAME SC2DataHelperTests COMMAND SC2DataHelperTests -o "${CMAKE_CURRENT_BINARY_DIR}/core-tests-$<CONFIG>.txt,txt")

add_executable(SC2OptimizeFolder
    src/tools/OptimizeFolder.cpp
    src/core/AnalysisModels.cpp
    src/core/AnalysisIndex.cpp
    src/core/ScannedFileReader.cpp
    src/core/AssetFileRules.cpp
    src/core/AssetReferenceScanner.cpp
    src/core/AssetOptimizationAnalyzer.cpp
    src/core/TriggerPerformanceAnalyzer.cpp
    src/core/XmlCleanupUtils.cpp
    src/core/SemanticDuplicateAnalyzer.cpp
    src/core/CatalogLinkSchema.cpp
    src/core/UnifiedReferenceIndex.cpp
    src/core/ArchiveReferenceRewriter.cpp
    src/core/FolderAnalyzer.cpp
    src/core/BackupManager.cpp
    src/core/Sc2Archive.cpp
    src/core/CatalogEnumRepair.cpp
    src/core/XmlLoader.cpp
    src/core/DuplicateFinder.cpp
    src/core/MergeService.cpp
    src/core/DeepCleanupService.cpp
    src/core/ConfigManager.cpp
)
target_include_directories(SC2OptimizeFolder PRIVATE src)
target_link_libraries(SC2OptimizeFolder PRIVATE
    Qt6::Widgets
    pugixml
    StormLib::storm
    nlohmann_json::nlohmann_json
)
target_compile_definitions(SC2OptimizeFolder PRIVATE SC2DH_USE_STORMLIB=1 UNICODE _UNICODE)

if (SC2DH_HAVE_LIBZIP)
    target_compile_definitions(SC2OptimizeFolder PRIVATE SC2DH_USE_LIBZIP=1)
    if (TARGET libzip::zip)
        target_link_libraries(SC2OptimizeFolder PRIVATE libzip::zip)
    else()
        target_link_libraries(SC2OptimizeFolder PRIVATE ${LIBZIP_LIBRARY})
        target_include_directories(SC2OptimizeFolder PRIVATE ${LIBZIP_INCLUDE_DIR})
    endif()
endif()

add_executable(SC2DataCollectionProbe
    src/tools/DataCollectionProbe.cpp
    src/tools/CatalogActions.cpp
    src/core/ConfigManager.cpp
    src/core/AnalysisModels.cpp
    src/core/AnalysisIndex.cpp
    src/core/ScannedFileReader.cpp
    src/core/AssetFileRules.cpp
    src/core/AssetReferenceScanner.cpp
    src/core/AssetOptimizationAnalyzer.cpp
    src/core/TriggerPerformanceAnalyzer.cpp
    src/core/XmlCleanupUtils.cpp
    src/core/SemanticDuplicateAnalyzer.cpp
    src/core/CatalogLinkSchema.cpp
    src/core/UnifiedReferenceIndex.cpp
    src/core/ArchiveReferenceRewriter.cpp
    src/core/FolderAnalyzer.cpp
    src/core/BackupManager.cpp
    src/core/Sc2Archive.cpp
    src/core/CatalogEnumRepair.cpp
    src/core/XmlLoader.cpp
    src/core/DuplicateFinder.cpp
    src/core/MergeService.cpp
    src/core/UnitFamilyDetector.cpp
    src/core/FamilyLayout.cpp
    src/core/StandardNamePlanner.cpp
    src/core/ReferenceRenamer.cpp
    src/core/DataCollectionAliasMapper.cpp
    src/core/DataCollectionPreservation.cpp
    src/core/DataCollectionUnitBuilder.cpp
    src/core/DeepCleanupService.cpp
)
if (Python3_Interpreter_FOUND)
    add_test(NAME SC2CatalogActions COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_catalog_actions.py" "$<TARGET_FILE:SC2DataCollectionProbe>")
    add_dependencies(SC2DataHelperTests SC2DataCollectionProbe)
endif()
target_include_directories(SC2DataCollectionProbe PRIVATE src)
target_link_libraries(SC2DataCollectionProbe PRIVATE
    Qt6::Widgets
    pugixml
    StormLib::storm
    nlohmann_json::nlohmann_json
)
target_compile_definitions(SC2DataCollectionProbe PRIVATE SC2DH_USE_STORMLIB=1 UNICODE _UNICODE)

if (SC2DH_HAVE_LIBZIP)
    target_compile_definitions(SC2DataCollectionProbe PRIVATE SC2DH_USE_LIBZIP=1)
    if (TARGET libzip::zip)
        target_link_libraries(SC2DataCollectionProbe PRIVATE libzip::zip)
    else()
        target_link_libraries(SC2DataCollectionProbe PRIVATE ${LIBZIP_LIBRARY})
        target_include_directories(SC2DataCollectionProbe PRIVATE ${LIBZIP_INCLUDE_DIR})
    endif()
endif()

add_executable(SC2OptimizeMaps
    src/tools/OptimizeMaps.cpp
    src/core/AnalysisModels.cpp
    src/core/AnalysisIndex.cpp
    src/core/ScannedFileReader.cpp
    src/core/AssetFileRules.cpp
    src/core/AssetReferenceScanner.cpp
    src/core/AssetOptimizationAnalyzer.cpp
    src/core/TriggerPerformanceAnalyzer.cpp
    src/core/XmlCleanupUtils.cpp
    src/core/SemanticDuplicateAnalyzer.cpp
    src/core/CatalogLinkSchema.cpp
    src/core/UnifiedReferenceIndex.cpp
    src/core/ArchiveReferenceRewriter.cpp
    src/core/FolderAnalyzer.cpp
    src/core/BackupManager.cpp
    src/core/Sc2Archive.cpp
    src/core/CatalogEnumRepair.cpp
    src/core/XmlLoader.cpp
    src/core/DuplicateFinder.cpp
    src/core/MergeService.cpp
    src/core/UnitFamilyDetector.cpp
    src/core/StandardNamePlanner.cpp
    src/core/ReferenceRenamer.cpp
    src/core/DataCollectionAliasMapper.cpp
    src/core/DataCollectionPreservation.cpp
    src/core/DataCollectionUnitBuilder.cpp
    src/core/DeepCleanupService.cpp
)
target_include_directories(SC2OptimizeMaps PRIVATE src)
target_link_libraries(SC2OptimizeMaps PRIVATE
    Qt6::Widgets
    pugixml
    StormLib::storm
    nlohmann_json::nlohmann_json
)
target_compile_definitions(SC2OptimizeMaps PRIVATE SC2DH_USE_STORMLIB=1 UNICODE _UNICODE)

if (SC2DH_HAVE_LIBZIP)
    target_compile_definitions(SC2OptimizeMaps PRIVATE SC2DH_USE_LIBZIP=1)
    if (TARGET libzip::zip)
        target_link_libraries(SC2OptimizeMaps PRIVATE libzip::zip)
    else()
        target_link_libraries(SC2OptimizeMaps PRIVATE ${LIBZIP_LIBRARY})
        target_include_directories(SC2OptimizeMaps PRIVATE ${LIBZIP_INCLUDE_DIR})
    endif()
endif()

add_executable(SC2RepairMapEnums
    src/tools/RepairMapEnums.cpp
    src/core/CatalogEnumRepair.cpp
    src/core/Sc2Archive.cpp
)
target_include_directories(SC2RepairMapEnums PRIVATE src)
target_link_libraries(SC2RepairMapEnums PRIVATE
    Qt6::Core
    pugixml
    StormLib::storm
    nlohmann_json::nlohmann_json
)
target_compile_definitions(SC2RepairMapEnums PRIVATE SC2DH_USE_STORMLIB=1 UNICODE _UNICODE)

if (SC2DH_HAVE_LIBZIP)
    target_compile_definitions(SC2RepairMapEnums PRIVATE SC2DH_USE_LIBZIP=1)
    if (TARGET libzip::zip)
        target_link_libraries(SC2RepairMapEnums PRIVATE libzip::zip)
    else()
        target_link_libraries(SC2RepairMapEnums PRIVATE ${LIBZIP_LIBRARY})
        target_include_directories(SC2RepairMapEnums PRIVATE ${LIBZIP_INCLUDE_DIR})
    endif()
endif()

add_executable(SC2DecorOptimizeMap
    src/tools/DecorOptimizeMap.cpp
    src/core/AnalysisModels.cpp
    src/core/AnalysisIndex.cpp
    src/core/ScannedFileReader.cpp
    src/core/AssetFileRules.cpp
    src/core/AssetReferenceScanner.cpp
    src/core/UnifiedReferenceIndex.cpp
    src/core/AssetOptimizationAnalyzer.cpp
    src/core/TriggerPerformanceAnalyzer.cpp
    src/core/DecorationStreamingPlanner.cpp
    src/core/MapRegionRepository.cpp
    src/core/DecorationMapCopyService.cpp
    src/core/DecorationGuiActionBuilder.cpp
    src/core/XmlCleanupUtils.cpp
    src/core/SemanticDuplicateAnalyzer.cpp
    src/core/CatalogLinkSchema.cpp
    src/core/FolderAnalyzer.cpp
    src/core/BackupManager.cpp
    src/core/Sc2Archive.cpp
    src/core/XmlLoader.cpp
    src/core/DeepCleanupService.cpp
)
target_include_directories(SC2DecorOptimizeMap PRIVATE src)
target_link_libraries(SC2DecorOptimizeMap PRIVATE
    Qt6::Core
    pugixml
    StormLib::storm
    nlohmann_json::nlohmann_json
)
target_compile_definitions(SC2DecorOptimizeMap PRIVATE SC2DH_USE_STORMLIB=1 UNICODE _UNICODE)
sc2dh_apply_version_definitions(SC2DecorOptimizeMap)

if (SC2DH_HAVE_LIBZIP)
    target_compile_definitions(SC2DecorOptimizeMap PRIVATE SC2DH_USE_LIBZIP=1)
    if (TARGET libzip::zip)
        target_link_libraries(SC2DecorOptimizeMap PRIVATE libzip::zip)
    else()
        target_link_libraries(SC2DecorOptimizeMap PRIVATE ${LIBZIP_LIBRARY})
        target_include_directories(SC2DecorOptimizeMap PRIVATE ${LIBZIP_INCLUDE_DIR})
    endif()
endif()

add_test(NAME SC2DecorOptimizeMapHelp COMMAND SC2DecorOptimizeMap --help)
add_dependencies(SC2DataHelperTests SC2DecorOptimizeMap)

add_executable(SC2Beta2RealMapValidation
    src/tools/Beta2RealMapValidation.cpp
    src/core/AnalysisModels.cpp
    src/core/AnalysisIndex.cpp
    src/core/ScannedFileReader.cpp
    src/core/AssetFileRules.cpp
    src/core/AssetReferenceScanner.cpp
    src/core/UnifiedReferenceIndex.cpp
    src/core/AssetOptimizationAnalyzer.cpp
    src/core/TriggerPerformanceAnalyzer.cpp
    src/core/DecorationStreamingPlanner.cpp
    src/core/MapRegionRepository.cpp
    src/core/DecorationMapCopyService.cpp
    src/core/DecorationGuiActionBuilder.cpp
    src/core/XmlCleanupUtils.cpp
    src/core/SemanticDuplicateAnalyzer.cpp
    src/core/CatalogLinkSchema.cpp
    src/core/FolderAnalyzer.cpp
    src/core/BackupManager.cpp
    src/core/Sc2Archive.cpp
    src/core/ArchiveCompressionService.cpp
    src/core/XmlLoader.cpp
    src/core/DeepCleanupService.cpp
)
target_include_directories(SC2Beta2RealMapValidation PRIVATE src)
target_link_libraries(SC2Beta2RealMapValidation PRIVATE
    Qt6::Core
    pugixml
    StormLib::storm
    nlohmann_json::nlohmann_json
)
target_compile_definitions(SC2Beta2RealMapValidation PRIVATE SC2DH_USE_STORMLIB=1 UNICODE _UNICODE)
sc2dh_apply_version_definitions(SC2Beta2RealMapValidation)

if (SC2DH_HAVE_LIBZIP)
    target_compile_definitions(SC2Beta2RealMapValidation PRIVATE SC2DH_USE_LIBZIP=1)
    if (TARGET libzip::zip)
        target_link_libraries(SC2Beta2RealMapValidation PRIVATE libzip::zip)
    else()
        target_link_libraries(SC2Beta2RealMapValidation PRIVATE ${LIBZIP_LIBRARY})
        target_include_directories(SC2Beta2RealMapValidation PRIVATE ${LIBZIP_INCLUDE_DIR})
    endif()
endif()

add_test(NAME SC2Beta2RealMapValidationHelp COMMAND SC2Beta2RealMapValidation --help)
add_dependencies(SC2DataHelperTests SC2Beta2RealMapValidation)

# The structural index is generated offline; runtime never invokes Python.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    execute_process(COMMAND "${Python3_EXECUTABLE}" -c "import lxml"
        RESULT_VARIABLE SC2DH_LXML_AVAILABLE OUTPUT_QUIET ERROR_QUIET)
    if(SC2DH_LXML_AVAILABLE EQUAL 0)
        add_test(NAME SC2GuiTypeBindingTests
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_gui_type_bindings.py")
        add_test(NAME SC2CatalogIndexTests
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_catalog_index.py")
    endif()
endif()

# Explicit read-only analysis and benchmark helper.
add_executable(SC2CatalogAnalysisProbe
    src/tools/AnalysisProbe.cpp
    src/core/AnalysisModels.cpp
    src/core/AnalysisIndex.cpp
    src/core/ScannedFileReader.cpp
    src/core/AssetFileRules.cpp
    src/core/AssetReferenceScanner.cpp
    src/core/UnifiedReferenceIndex.cpp
    src/core/AssetOptimizationAnalyzer.cpp
    src/core/TriggerPerformanceAnalyzer.cpp
    src/core/DecorationStreamingPlanner.cpp
    src/core/MapRegionRepository.cpp
    src/core/DecorationMapCopyService.cpp
    src/core/DecorationGuiActionBuilder.cpp
    src/core/XmlCleanupUtils.cpp
    src/core/SemanticDuplicateAnalyzer.cpp
    src/core/CatalogLinkSchema.cpp
    src/core/FolderAnalyzer.cpp
    src/core/BackupManager.cpp
    src/core/Sc2Archive.cpp
    src/core/ArchiveCompressionService.cpp
    src/core/XmlLoader.cpp
    src/core/DeepCleanupService.cpp
)
target_include_directories(SC2CatalogAnalysisProbe PRIVATE src)
target_link_libraries(SC2CatalogAnalysisProbe PRIVATE
    Qt6::Core
    pugixml
    StormLib::storm
    nlohmann_json::nlohmann_json
)
target_compile_definitions(SC2CatalogAnalysisProbe PRIVATE SC2DH_USE_STORMLIB=1 UNICODE _UNICODE)
sc2dh_apply_version_definitions(SC2CatalogAnalysisProbe)

if (SC2DH_HAVE_LIBZIP)
    target_compile_definitions(SC2CatalogAnalysisProbe PRIVATE SC2DH_USE_LIBZIP=1)
    if (TARGET libzip::zip)
        target_link_libraries(SC2CatalogAnalysisProbe PRIVATE libzip::zip)
    else()
        target_link_libraries(SC2CatalogAnalysisProbe PRIVATE ${LIBZIP_LIBRARY})
        target_include_directories(SC2CatalogAnalysisProbe PRIVATE ${LIBZIP_INCLUDE_DIR})
    endif()
endif()


if(WIN32)
 target_link_libraries(SC2CatalogAnalysisProbe PRIVATE Psapi)
endif()

add_executable(SC2ModkitDataProbe
    src/tools/ModkitDataProbe.cpp
    src/core/ModkitMcpClient.cpp
)
target_include_directories(SC2ModkitDataProbe PRIVATE src)
target_link_libraries(SC2ModkitDataProbe PRIVATE Qt6::Core)
sc2dh_apply_version_definitions(SC2ModkitDataProbe)

add_dependencies(SC2DataHelperTests SC2OptimizeFolder)
