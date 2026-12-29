cmake_minimum_required(VERSION 3.30)
project(factory_planner VERSION 0.14.0 LANGUAGES CXX)

# Define FACTORY_PLANNER_ROOT_DIR pointing to project root directory
get_filename_component(FACTORY_PLANNER_ROOT_DIR ${CMAKE_SOURCE_DIR}/.. ABSOLUTE CACHE)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

list(APPEND CMAKE_MODULE_PATH ${FACTORY_PLANNER_ROOT_DIR}/misc/cmake-modules)

include(FetchContent)
FetchContent_Declare(
        googletest
        URL https://github.com/google/googletest/archive/03597a01ee50ed33e9dfd640b249b4be3799d395.zip
)

FetchContent_MakeAvailable(googletest)

# Find system packages
find_package(OpenGL REQUIRED)

FetchContent_Declare(
        glfw
        GIT_REPOSITORY https://github.com/glfw/glfw.git
        GIT_TAG        3.4
)
FetchContent_MakeAvailable(glfw)

# Check if the 'glfw' target exists, if not, alias it (depending on how glfw builds)
if(NOT TARGET glfw)
    # Sometimes it builds as glfw3 or similar, ensuring compatibility
    if(TARGET glfw3)
        add_library(glfw ALIAS glfw3)
    endif()
endif()

if (UNIX AND NOT APPLE)
    # Only look for X11 on Linux
    find_package(X11 REQUIRED)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(re2 REQUIRED re2 IMPORTED_TARGET)
endif()

find_package(ortools REQUIRED)

# Define a project-wide compile definition (equivalent to -DOR_PROTO_DLL=)
add_compile_definitions(OR_PROTO_DLL=)
if(WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
set(EXTERNAL_DIR ${CMAKE_SOURCE_DIR}/external)
message(STATUS "EXTERNAL_DIR = ${EXTERNAL_DIR}")

set(NFD_PORTAL ON CACHE BOOL "Enable portal implementation" FORCE)
add_subdirectory(${EXTERNAL_DIR}/nativefiledialog-extended)

# ---- ImGui static lib (sources collected from external/) ----
file(GLOB IMGUI_SOURCES
        ${EXTERNAL_DIR}/imgui/*.cpp
)
file(GLOB IMGUI_BACKENDS
        ${EXTERNAL_DIR}/imgui/backends/imgui_impl_glfw.*
        ${EXTERNAL_DIR}/imgui/backends/imgui_impl_opengl3.*
)

list(LENGTH IMGUI_SOURCES IMGUI_SRC_COUNT)
if(IMGUI_SRC_COUNT EQUAL 0)
    message(FATAL_ERROR "No ImGui sources found in ${EXTERNAL_DIR}/imgui — check EXTERNAL_DIR and filenames.")
endif()

add_library(imgui STATIC ${IMGUI_SOURCES} ${IMGUI_BACKENDS})
target_include_directories(imgui PUBLIC ${EXTERNAL_DIR}/imgui)
target_link_libraries(imgui PUBLIC OpenGL::GL glfw)

# ---- Headless graph_geometry static lib (ImGui-free Vec2/Rect, GridSnap & WireGeometry) ----
set(GRAPH_GEOMETRY_SRC
        src/core/graph/GraphMath.h
        src/core/graph/GridSnap.h
        src/core/graph/WireGeometry.h
        src/core/graph/WireGeometry.cpp
)
add_library(graph_geometry STATIC ${GRAPH_GEOMETRY_SRC})
target_include_directories(graph_geometry PUBLIC ${CMAKE_SOURCE_DIR}/src)
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${GRAPH_GEOMETRY_SRC})

# ---- ImGui Node Editor static lib ----
file(GLOB NODE_EDITOR_SOURCES
        ${EXTERNAL_DIR}/imgui-node-editor/*.cpp
        ${EXTERNAL_DIR}/imgui-node-editor/*.h
)
list(LENGTH NODE_EDITOR_SOURCES NODE_EDITOR_SRC_COUNT)
if(NODE_EDITOR_SRC_COUNT EQUAL 0)
    message(FATAL_ERROR "No imgui-node-editor sources found in ${EXTERNAL_DIR}/imgui-node-editor — check EXTERNAL_DIR and filenames.")
endif()

add_library(imgui_node_editor STATIC ${NODE_EDITOR_SOURCES})
target_include_directories(imgui_node_editor PUBLIC ${EXTERNAL_DIR}/imgui-node-editor)
target_link_libraries(imgui_node_editor PUBLIC imgui graph_geometry)

# ---- Headless core_gamedata static lib (no ImGui, GLFW, GL, NFD, or OR-Tools) ----
set(CORE_GAMEDATA_SRC
        src/common/FilesystemUtils.h
        src/common/NumberFormat.h
        src/common/StringUtils.h

        src/core/expr/ExprValue.h
        src/core/expr/ExprDiagnostic.h
        src/core/expr/ExprDiagnostic.cpp
        src/core/expr/ExprEnv.h
        src/core/expr/ExprAst.h
        src/core/expr/ExprCompiler.h
        src/core/expr/ExprCompiler.cpp
        src/core/expr/ExprEvaluator.h
        src/core/expr/ExprEvaluator.cpp
        src/core/expr/UserMathExpr.h
        src/core/expr/UserMathExpr.cpp

        src/core/data/GameData.h
        src/core/data/GameDataV4.h
        src/core/data/GameDataLoader.h
        src/core/data/GameDataLoaderInternal.h
        src/core/data/GameDataLoader.cpp
        src/core/data/GameDataLoaderEntities.cpp
        src/core/data/GameDataLoaderProfiles.cpp
        src/core/data/GameDataLoaderRecipes.cpp
        src/core/data/GameDataLoaderUi.cpp
        src/core/data/NodeEvaluator.h
        src/core/data/NodeEvaluator.cpp
        src/core/data/GameDataScanner.h
        src/core/data/ReportGrouping.h
        src/core/data/ReportGrouping.cpp
        src/core/data/PngInfo.h
        src/core/data/PngInfo.cpp
        src/core/data/IconPak.h
        src/core/data/IconPak.cpp
        src/core/data/RecipeSearchIndex.h
        src/core/data/RecipeSearchIndex.cpp
)

add_library(core_gamedata STATIC ${CORE_GAMEDATA_SRC})
target_include_directories(core_gamedata PUBLIC
        ${CMAKE_SOURCE_DIR}/external
        ${CMAKE_SOURCE_DIR}/src
)
target_link_libraries(core_gamedata PUBLIC absl::log)
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${CORE_GAMEDATA_SRC})

# ---- gamedata_tool embedded authoring guides ----
set(GUIDE_PROMPT_MD "${CMAKE_SOURCE_DIR}/docs/authoring/pack-author-prompt.md")
set(GUIDE_REFERENCE_MD "${CMAKE_SOURCE_DIR}/docs/gamedata-v4.md")
set(GUIDE_EMBED_TEMPLATE "${CMAKE_SOURCE_DIR}/src/tools/gamedata_tool/GuideEmbed.cpp.in")
set(GUIDE_EMBED_SCRIPT "${CMAKE_SOURCE_DIR}/src/tools/gamedata_tool/EmbedGuideDocs.cmake")
set(GUIDE_EMBED_CPP "${CMAKE_BINARY_DIR}/generated/GuideEmbed.cpp")

add_custom_command(
        OUTPUT "${GUIDE_EMBED_CPP}"
        COMMAND ${CMAKE_COMMAND}
                -DPROMPT_FILE=${GUIDE_PROMPT_MD}
                -DREFERENCE_FILE=${GUIDE_REFERENCE_MD}
                -DTEMPLATE_FILE=${GUIDE_EMBED_TEMPLATE}
                -DOUTPUT_FILE=${GUIDE_EMBED_CPP}
                -P ${GUIDE_EMBED_SCRIPT}
        DEPENDS
                "${GUIDE_PROMPT_MD}"
                "${GUIDE_REFERENCE_MD}"
                "${GUIDE_EMBED_TEMPLATE}"
                "${GUIDE_EMBED_SCRIPT}"
        COMMENT "Embedding GameData v4 authoring guides into GuideEmbed.cpp..."
        VERBATIM
)

# ---- gamedata_tool CLI library + executable ----
set(GAMEDATA_TOOL_LIB_SRC
        src/tools/gamedata_tool/Args.h
        src/tools/gamedata_tool/Args.cpp
        src/tools/gamedata_tool/Commands.h
        src/tools/gamedata_tool/GuideEmbed.h
        src/tools/gamedata_tool/IconToolUtils.h
        src/tools/gamedata_tool/IconToolUtils.cpp
        src/tools/gamedata_tool/CmdInit.cpp
        src/tools/gamedata_tool/CmdValidate.cpp
        src/tools/gamedata_tool/CmdEval.cpp
        src/tools/gamedata_tool/CmdStats.cpp
        src/tools/gamedata_tool/CmdCheckIcons.cpp
        src/tools/gamedata_tool/CmdPruneIcons.cpp
        src/tools/gamedata_tool/CmdPackIcons.cpp
        src/tools/gamedata_tool/CmdGuide.cpp
        ${GUIDE_EMBED_CPP}
)

add_library(gamedata_tool_lib STATIC ${GAMEDATA_TOOL_LIB_SRC})
target_link_libraries(gamedata_tool_lib PUBLIC core_gamedata)
target_compile_definitions(gamedata_tool_lib PRIVATE GAMEDATA_TOOL_VERSION="${PROJECT_VERSION}")
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES
        src/tools/gamedata_tool/Args.h
        src/tools/gamedata_tool/Args.cpp
        src/tools/gamedata_tool/Commands.h
        src/tools/gamedata_tool/GuideEmbed.h
        src/tools/gamedata_tool/IconToolUtils.h
        src/tools/gamedata_tool/IconToolUtils.cpp
        src/tools/gamedata_tool/CmdInit.cpp
        src/tools/gamedata_tool/CmdValidate.cpp
        src/tools/gamedata_tool/CmdEval.cpp
        src/tools/gamedata_tool/CmdStats.cpp
        src/tools/gamedata_tool/CmdCheckIcons.cpp
        src/tools/gamedata_tool/CmdPruneIcons.cpp
        src/tools/gamedata_tool/CmdPackIcons.cpp
        src/tools/gamedata_tool/CmdGuide.cpp
)

add_executable(gamedata_tool src/tools/gamedata_tool/main.cpp)
target_link_libraries(gamedata_tool
        PRIVATE
        gamedata_tool_lib
        absl::log_initialize
        absl::log_globals
)

# ---- Headless core_graph static lib (graph, solver, layout, generator — no ImGui/GLFW/GL/NFD) ----
set(CORE_GRAPH_SRC
        src/common/NumberFormat.h

        src/core/graph/Connection.h
        src/core/graph/Port.h
        src/core/graph/Subgraph.h
        src/core/graph/SubgraphView.h
        src/core/graph/SubgraphView.cpp
        src/core/graph/Node.h
        src/core/graph/NodeLayout.h
        src/core/graph/NodeLayout.cpp
        src/core/graph/GraphLayout.h
        src/core/graph/GraphLayout.cpp
        src/core/graph/ProductionGenerator.h
        src/core/graph/ProductionGeneratorInternal.h
        src/core/graph/ProductionGeneratorLpInternal.h
        src/core/graph/ProductionGenerator.cpp
        src/core/graph/ProductionGeneratorIndex.cpp
        src/core/graph/ProductionGeneratorCone.cpp
        src/core/graph/ProductionGeneratorEval.cpp
        src/core/graph/ProductionGeneratorLp.cpp
        src/core/graph/ProductionGeneratorMilp.cpp
        src/core/graph/ProductionGeneratorSynth.cpp
        src/core/graph/FactoryGraph.h
        src/core/graph/FactoryGraph.cpp
        src/core/graph/ProjectMigrator.h
        src/core/graph/ProjectMigrator.cpp
        src/core/graph/GraphDiagnostics.h
        src/core/graph/GraphDiagnostics.cpp
        src/core/graph/ScopedTotals.h
        src/core/graph/ScopedTotals.cpp
        src/core/graph/FactorySolver.h
        src/core/graph/FactorySolver.cpp
)

add_library(core_graph STATIC ${CORE_GRAPH_SRC})
target_link_libraries(core_graph
        PUBLIC
        core_gamedata
        graph_geometry
        absl::log
        ortools::ortools
)
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${CORE_GRAPH_SRC})

# ---- generate_tool headless CLI library + executable ----
set(GENERATE_TOOL_LIB_SRC
        src/tools/generate_tool/GenerateCli.h
        src/tools/generate_tool/GenerateCliInternal.h
        src/tools/generate_tool/GenerateCli.cpp
        src/tools/generate_tool/GenerateEval.cpp
)
add_library(generate_tool_lib STATIC ${GENERATE_TOOL_LIB_SRC})
target_link_libraries(generate_tool_lib PUBLIC core_graph)
target_compile_definitions(generate_tool_lib PRIVATE GENERATE_TOOL_VERSION="${PROJECT_VERSION}")
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${GENERATE_TOOL_LIB_SRC})

add_executable(generate_tool src/tools/generate_tool/main.cpp)
target_link_libraries(generate_tool
        PRIVATE
        generate_tool_lib
        absl::log_initialize
        absl::log_globals
)

set(FACTORY_PLANNER_LIB_SRC
        src/app/Application.h
        src/app/Application.cpp

        src/common/CopyBuffer.h
        src/common/IdUtils.h

        src/core/data/GameDataManager.h
        src/core/data/GameDataManager.cpp

        src/editor/Theme.h
        src/editor/Theme.cpp
        src/editor/factory_planner/FactoryNodeEditor.h
        src/editor/factory_planner/FactoryNodeEditorInternal.h
        src/editor/factory_planner/FactoryNodeEditor.cpp
        src/editor/factory_planner/FactoryNodeEditorHelpers.cpp
        src/editor/factory_planner/FactoryNodeEditorNavigation.cpp
        src/editor/factory_planner/FactoryNodeEditorActions.cpp
        src/editor/factory_planner/FactoryNodeEditorCanvasRender.cpp
        src/editor/factory_planner/FactoryNodeEditorInteractions.cpp
        src/editor/factory_planner/FactoryNodeEditorRecipePicker.cpp
        src/editor/factory_planner/FactoryNodeEditorParameters.cpp
        src/editor/factory_planner/FactoryNodeEditorTooltips.cpp
        src/editor/factory_planner/FactoryNodeEditorTotalsPanels.cpp
        src/editor/factory_planner/FactoryNodeEditorInspector.cpp
        src/editor/factory_planner/FactoryNodeEditorSidePanels.cpp
        src/editor/factory_planner/FactoryNodeEditorGenerator.cpp
        src/editor/widgets/MathInput.h
        src/editor/widgets/MathInput.cpp
        src/editor/widgets/VectorIcons.h
        src/editor/widgets/VectorIcons.cpp

        src/services/BulkEdit.h
        src/services/BulkEdit.cpp
        src/services/GameDataCache.h
        src/services/GameDataCache.cpp
        src/services/ProjectIo.cpp
        src/services/ProjectIo.h
        src/services/UndoRedoSystem.cpp
        src/services/UndoRedoSystem.h
        src/services/SettingsManager.cpp
        src/services/SettingsManager.h
        src/editor/settings_editor/SettingsEditor.cpp
        src/editor/settings_editor/SettingsEditor.h
        src/services/SessionManager.cpp
        src/services/SessionManager.h
        src/services/RecentFiles.cpp
        src/services/RecentFiles.h
        src/common/TextureUtils.h
        src/common/TextureUtils.cpp
        src/services/TextureManager.h
        src/services/TextureManager.cpp
        src/services/FontRegistry.h
        src/services/FontRegistry.cpp
        src/services/IconSourceResolver.h
        src/services/IconSourceResolver.cpp
        src/services/IconLoader.h
        src/services/IconLoader.cpp
        src/services/IconCache.h
        src/services/IconCache.cpp
        src/services/NotificationManager.cpp
        src/services/NotificationManager.h
        src/common/FramePacer.h
)

add_library(factory_planner_lib STATIC ${FACTORY_PLANNER_LIB_SRC})

if(!WIN32)
    add_executable(factory_planner src/app/main.cpp)
else()
    add_executable(factory_planner WIN32 src/app/main.cpp)
    if(MSVC)
        # Force the linker to use standard main() instead of looking for WinMain()
        target_link_options(factory_planner PRIVATE "/ENTRY:mainCRTStartup")
    endif()
endif()

# Include directories for the target
target_include_directories(factory_planner_lib PUBLIC
        ${CMAKE_SOURCE_DIR}/external
        ${CMAKE_SOURCE_DIR}/src
)

# Organize sources in IDEs
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${FACTORY_PLANNER_LIB_SRC})

# Link libraries using modern target_link_libraries
target_link_libraries(factory_planner_lib
        PUBLIC
        core_graph
        imgui
        imgui_node_editor
        nfd
        glfw
        OpenGL::GL
        absl::flags
        absl::log_sink
        absl::failure_signal_handler
)

if (UNIX AND NOT APPLE)
    target_link_libraries(factory_planner_lib PRIVATE ${X11_LIBRARIES})
endif()

target_link_libraries(factory_planner
        PRIVATE
        factory_planner_lib
)

# Set runtime output dir
set(_BinDir ${CMAKE_BINARY_DIR}/bin)
set_target_properties(factory_planner gamedata_tool generate_tool PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${_BinDir}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${_BinDir}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${_BinDir}"
        VS_DEBUGGER_WORKING_DIRECTORY "${_BinDir}"
)

if (UNIX AND NOT APPLE)
    set_target_properties(factory_planner gamedata_tool generate_tool PROPERTIES
            BUILD_RPATH "$ORIGIN/lib;${CMAKE_SOURCE_DIR}/external/or-tools/lib"
            INSTALL_RPATH "$ORIGIN/lib"
    )
endif()

# Install rules (optional)
install(TARGETS factory_planner gamedata_tool generate_tool RUNTIME DESTINATION bin)

enable_testing()
add_subdirectory(tests)

add_custom_command(
        TARGET factory_planner POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/data/assets"
        "$<TARGET_FILE_DIR:factory_planner>/assets"
        COMMENT "Copying runtime data and assets to output directory..."
)

# Optional local packs directory copied next to the executable at build time.
set(_DEFAULT_FP_PACKS_DIR "")
if(EXISTS "${CMAKE_SOURCE_DIR}/../factory-planner-packs/packs")
    get_filename_component(_DEFAULT_FP_PACKS_DIR "${CMAKE_SOURCE_DIR}/../factory-planner-packs/packs" ABSOLUTE)
endif()
set(FP_PACKS_DIR "${_DEFAULT_FP_PACKS_DIR}" CACHE PATH
        "Optional path to a game-data packs directory (default: ../factory-planner-packs/packs if it exists)")

if(NOT "${FP_PACKS_DIR}" STREQUAL "")
    if(EXISTS "${FP_PACKS_DIR}")
        message(STATUS "FP_PACKS_DIR = ${FP_PACKS_DIR} (will copy to <bin>/game_data post-build)")
        add_custom_command(
                TARGET factory_planner POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${FP_PACKS_DIR}"
                "$<TARGET_FILE_DIR:factory_planner>/game_data"
                COMMENT "Copying game-data packs from FP_PACKS_DIR to output directory..."
        )
    else()
        message(WARNING "FP_PACKS_DIR is set to '${FP_PACKS_DIR}', which does not exist; skipping game_data copy.")
    endif()
else()
    message(STATUS "FP_PACKS_DIR not set; skipping game_data post-build copy (pass -DFP_PACKS_DIR=... or --game_data_dir=... at runtime).")
endif()

if(WIN32)
    add_custom_command(TARGET factory_planner POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/external/or-tools/bin"
            "$<TARGET_FILE_DIR:factory_planner>"
            COMMENT "Copying missing DLLs..."
    )
endif()