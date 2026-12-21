project(factory_planner_tests LANGUAGES CXX)

include(GoogleTest)

add_executable(
        factory_planner_tests
        test_factory_graph.cpp
        test_factory_solver.cpp
        test_undo_redo_system.cpp
        test_frame_pacer.cpp
        test_number_format.cpp
        ApplicationTestFixture.h
        test_application.cpp
        test_editor_v4_ui.cpp
        test_editor_canvas_and_workbench.cpp
        test_editor_subgraphs_ui.cpp
        test_editor_auto_layout_ui.cpp
        test_editor_generator_ui.cpp
        test_graph_layout.cpp
        test_production_generator.cpp
        test_golden.cpp
        test_expr.cpp
        test_gamedata_v4.cpp
        test_gamedata_tool.cpp
        test_generate_tool.cpp
        test_gamedata_icons.cpp
        test_lazy_icons.cpp
        test_workbench_helpers.cpp
        test_wire_geometry_and_waypoints.cpp
        test_node_cards_and_terminals.cpp
        test_snap_and_flow_perf.cpp
        test_subgraphs.cpp
        test_pack_migration.cpp
        test_notifications.cpp
        test_gamedata_cache.cpp
        test_async_load.cpp
)

target_link_libraries(
        factory_planner_tests
        PRIVATE
        gtest_main
        factory_planner_lib
        gamedata_tool_lib
        generate_tool_lib
)

target_compile_definitions(
        factory_planner_tests
        PRIVATE
        FP_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
)

if(WIN32)
    add_custom_command(TARGET factory_planner_tests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/external/or-tools/bin"
            "$<TARGET_FILE_DIR:factory_planner_tests>"
            COMMENT "Copying DLLs to factory_planner_tests..."
    )
endif()

if (UNIX AND NOT APPLE)
    set_target_properties(factory_planner_tests PROPERTIES
            BUILD_WITH_INSTALL_RPATH OFF
            BUILD_RPATH "${CMAKE_SOURCE_DIR}/external/or-tools/lib"
            INSTALL_RPATH "$ORIGIN/lib"
    )
endif()

gtest_discover_tests(factory_planner_tests
        DISCOVERY_MODE PRE_TEST
        PROPERTIES ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_SOURCE_DIR}/external/or-tools/lib"
)

add_test(
        NAME gamedata_tool_smoke
        COMMAND ${CMAKE_COMMAND}
                -DTOOL_EXE=$<TARGET_FILE:gamedata_tool>
                -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/gamedata_tool_smoke_tmp
                -P ${CMAKE_CURRENT_SOURCE_DIR}/gamedata_tool_smoke.cmake
)
if(UNIX AND NOT APPLE)
    set_tests_properties(gamedata_tool_smoke PROPERTIES
            ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_SOURCE_DIR}/external/or-tools/lib"
    )
endif()

