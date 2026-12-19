# ============================================================================
# QGroundControl Plugins Build Configuration
# ============================================================================

message(STATUS "QGC: Configuring plugins")

# Include plugin helper functions
include(${CMAKE_SOURCE_DIR}/cmake/modules/PluginHelpers.cmake)

# Automatically discover and build all plugin subdirectories
# CONFIGURE_DEPENDS ensures CMake reconfigures when plugin directories are added/removed
file(
    GLOB PLUGIN_DIRS CONFIGURE_DEPENDS
    RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/*"
)

foreach(plugin_dir ${PLUGIN_DIRS})
    if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/${plugin_dir}")
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${plugin_dir}/CMakeLists.txt")
            message(STATUS "QGC: Building plugin: ${plugin_dir}")
            add_subdirectory(${plugin_dir})
        endif()
    endif()
endforeach()
