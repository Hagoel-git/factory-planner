# End-to-end CLI smoke test for gamedata_tool: init -> validate -> eval -> pack-icons.
# Invoked by CTest via: cmake -DTOOL_EXE=<path> -DWORK_DIR=<dir> -P gamedata_tool_smoke.cmake

if(NOT TOOL_EXE)
    message(FATAL_ERROR "TOOL_EXE must be provided")
endif()
if(NOT WORK_DIR)
    message(FATAL_ERROR "WORK_DIR must be provided")
endif()

set(PKG_DIR "${WORK_DIR}/smoke_pkg")
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

function(run_tool step_name)
    execute_process(
        COMMAND "${TOOL_EXE}" ${ARGN}
        RESULT_VARIABLE rc
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err
    )
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR
            "gamedata_tool smoke step '${step_name}' failed with exit code ${rc}\n"
            "--- stdout ---\n${out}\n"
            "--- stderr ---\n${err}\n")
    endif()
endfunction()

run_tool("version" --version)
run_tool("init" init "${PKG_DIR}" --id smoke-game --name "Smoke Game" --icons)
run_tool("validate-loose" validate --werror "${PKG_DIR}")
run_tool("eval" eval "${PKG_DIR}" --recipe smelt-iron --machine smelter --machines 2)
run_tool("pack-icons" pack-icons "${PKG_DIR}" --verify)

if(NOT EXISTS "${PKG_DIR}/icons.pak")
    message(FATAL_ERROR "pack-icons did not produce ${PKG_DIR}/icons.pak")
endif()

# Remove loose icons to verify packed icons.pak validates cleanly with --werror.
file(REMOVE_RECURSE "${PKG_DIR}/icons")
run_tool("validate-pak" validate --werror "${PKG_DIR}")

file(REMOVE_RECURSE "${WORK_DIR}")
