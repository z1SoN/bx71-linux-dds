# Load with CMAKE_PROJECT_lvgl_simulator_INCLUDE from the LVGL Test project.
function(bx71_panel)
    get_target_property(sources lvgl_simulator SOURCES)
    list(REMOVE_ITEM sources src/hal.c)
    set_property(TARGET lvgl_simulator PROPERTY SOURCES "${sources}")
    target_sources(lvgl_simulator PRIVATE
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/j3.c"
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/touch.c")
    target_include_directories(lvgl_simulator PRIVATE
        "${CMAKE_SOURCE_DIR}/src" "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../libbx71_hw/include")
endfunction()
cmake_language(DEFER CALL bx71_panel)
