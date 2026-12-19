# ============================================================================
# QGroundControl Plugin Helper Functions
# ============================================================================

# The build-marker generator, shared with the packaged SDK's own copy of this
# module (cmake/install/InstallPluginSDK.cmake installs it beside
# QGCPluginAPIConfig.cmake, which includes it) so an out-of-tree plugin gets the
# identical marker from the identical code — the in-tree arm must be a strict
# substitute for find_package(QGCPluginAPI), never a superset. This is the one
# arm-specific input it needs: in-tree the SDK headers are the source tree.
set(QGC_PLUGIN_API_HEADER_DIR "${CMAKE_CURRENT_LIST_DIR}/../../src/PluginAPI")
include("${CMAKE_CURRENT_LIST_DIR}/../install/QGCPluginBuildMarker.cmake")

#[=======================================================================[.rst:
qgc_add_plugin
--------------

Single entry point for building a QGroundControl plugin. Configures the
plugin as a MODULE library, wires up its manifest, generates a per-build
marker symbol (qgcPluginBuildMarker, resolved at runtime from the mapped
image), and auto-deploys the built library to the host's runtime plugin
search path for the dev loop. TIER SDK links only the published QGCPluginAPI
+ Qt (D2's include boundary) — the only supported linkage.

Example usage:
  qgc_add_plugin(MyPlugin
      TIER SDK
      MANIFEST qgcplugin.json.in
      SOURCES
          MyPlugin.h
          MyPlugin.cc
      QRC_FILES
          MyPlugin.qrc
  )

Plugin-specific extras (extra Qt modules, extra include dirs, test
subdirectories, ...) are added by the caller with normal CMake commands
after calling qgc_add_plugin().

Pass NO_DEPLOY to skip the runtime auto-deploy step — for build-only fixtures
(e.g. test dylibs) that must never land in the real runtime plugin directory.

#]=======================================================================]

# qgc_add_plugin(<name> TIER SDK MANIFEST <manifest> [NO_DEPLOY] [SOURCES ...] [QRC_FILES ...])
function(qgc_add_plugin plugin_name)
    set(options NO_DEPLOY)
    set(oneValueArgs TIER MANIFEST)
    set(multiValueArgs SOURCES QRC_FILES)
    cmake_parse_arguments(PLUGIN "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    if(NOT PLUGIN_TIER STREQUAL "SDK")
        message(FATAL_ERROR "qgc_add_plugin(${plugin_name}): TIER ${PLUGIN_TIER} is not supported yet. " "SDK works today; QML is not implemented yet.")
    endif()

    if(NOT PLUGIN_MANIFEST)
        message(FATAL_ERROR "qgc_add_plugin(${plugin_name}): MANIFEST is required.")
    endif()

    # Build marker: the per-build discriminator the host reads back from the
    # mapped image (plugin-enable-disable-correctness U1). The generator lives in
    # cmake/install/QGCPluginBuildMarker.cmake, included above, because a
    # standalone plugin built against the packaged SDK must get exactly this and
    # there is no qgc_add_plugin() out there to give it.
    qgc_plugin_build_marker(
        ${plugin_name}
        OUT_SOURCE
        _qgc_plugin_marker_file
        MANIFEST
        ${PLUGIN_MANIFEST}
        SOURCES
        ${PLUGIN_SOURCES}
        QRC_FILES
        ${PLUGIN_QRC_FILES}
    )

    # Create the plugin as a MODULE library
    add_library(${plugin_name} MODULE ${PLUGIN_SOURCES} ${PLUGIN_QRC_FILES} ${_qgc_plugin_marker_file})

    # Manifest, embedded into the library via Q_PLUGIN_METADATA(... FILE "qgcplugin.json").
    # Configured into the binary dir so hostBuildId matches the host build; the binary dir
    # joins the include path below so moc can resolve the FILE reference.
    configure_file(${PLUGIN_MANIFEST} "${CMAKE_CURRENT_BINARY_DIR}/qgcplugin.json" @ONLY)
    target_include_directories(${plugin_name} PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

    # Enable Qt features. The output folder is one the host never scans: on Linux and Windows,
    # $<CONFIG>/plugins is the plugins folder beside the executable, which the host trusts, so
    # every example and test plugin built there would load without approval.
    set_target_properties(
        ${plugin_name}
        PROPERTIES
            AUTOMOC ON
            AUTORCC ON
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/plugin-modules"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/plugin-modules"
    )

    # As qgc_configure_target() does: moc must not wait for the static libraries the plugin links
    if(QGC_AUTOGEN_TARGET_DEPENDS)
        set_property(TARGET ${plugin_name} PROPERTY AUTOGEN_ORIGIN_DEPENDS OFF)
        set_property(
            TARGET ${plugin_name}
            APPEND
            PROPERTY AUTOGEN_TARGET_DEPENDS ${QGC_AUTOGEN_TARGET_DEPENDS}
        )
    endif()

    # Link only the published SDK + stock Qt. D2's include-boundary enforcement
    # is the build itself — with no src/ path on the include list, a plugin
    # reaching for a QGC internal fails to compile, not just to link.
    target_link_libraries(${plugin_name} PRIVATE QGCPluginAPI)

    # Platform-specific plugin extension
    if(WIN32)
        set_target_properties(
            ${plugin_name}
            PROPERTIES
                SUFFIX ".dll"
        )
    elseif(APPLE)
        set_target_properties(
            ${plugin_name}
            PROPERTIES
                SUFFIX ".dylib"
        )
    else()
        set_target_properties(
            ${plugin_name}
            PROPERTIES
                SUFFIX ".so"
        )
    endif()

    # An Android build produces an Android binary. Copying it into a Linux QGC's plugins
    # folder on the build machine would put a library there that QGC cannot load.
    if(PLUGIN_NO_DEPLOY OR ANDROID)
        message(STATUS "  Configured plugin: ${plugin_name} (tier ${PLUGIN_TIER}, no auto-deploy)")
        return()
    endif()

    # Auto-deploy plugin to runtime location after build (for development).
    # Mirrors QGCApplication::_setInstanceInfo()'s applicationName computation
    # (src/QGCApplication.cc) exactly, so the deploy dir always matches where
    # QGCPluginLoader::defaultPluginPaths() looks at runtime for any
    # QGC_APP_NAME / QGC_ORG_NAME / QGC_STABLE_BUILD combination.
    if(QGC_STABLE_BUILD)
        set(_qgc_plugin_app_name "${QGC_APP_NAME}")
    else()
        set(_qgc_plugin_app_name "${QGC_APP_NAME} Daily")
    endif()

    if(APPLE)
        set(_plugin_deploy_dir "$ENV{HOME}/Library/Application Support/${QGC_ORG_NAME}/${_qgc_plugin_app_name}/plugins")
    elseif(UNIX)
        set(_plugin_deploy_dir "$ENV{HOME}/.local/share/${QGC_ORG_NAME}/${_qgc_plugin_app_name}/plugins")
    elseif(WIN32)
        set(_plugin_deploy_dir "$ENV{APPDATA}/${QGC_ORG_NAME}/${_qgc_plugin_app_name}/plugins")
    endif()

    add_custom_command(
        TARGET ${plugin_name}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_plugin_deploy_dir}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:${plugin_name}> "${_plugin_deploy_dir}/"
        COMMENT "Deploying ${plugin_name} to ${_plugin_deploy_dir}"
    )

    message(STATUS "  Configured plugin: ${plugin_name} (tier ${PLUGIN_TIER})")
    message(STATUS "  ${plugin_name}: Will auto-deploy to ${_plugin_deploy_dir}")
endfunction()
