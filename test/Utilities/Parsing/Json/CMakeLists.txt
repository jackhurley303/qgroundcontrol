# ============================================================================
# JSON Parsing Utility Unit Tests
# Tests for JsonParsing validation and file parsing helpers
# ============================================================================

target_sources(
    QGCUnitTests
    PRIVATE
        JsonHelperTest.cc
        JsonHelperTest.h
        JsonParsingTest.cc
        JsonParsingTest.h
        JsonResourceAuditTest.cc
        JsonResourceAuditTest.h
)

target_include_directories(QGCUnitTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

add_qgc_test(JsonHelperTest LABELS Unit Utilities)
add_qgc_test(JsonParsingTest LABELS Unit Utilities)
# Parses every JSON file in resources, once untranslated and once per translation: 93 s on Windows Debug, over the 60 s
# Unit limit. The extended limit (180 s, 360 s with sanitizers) applies on every platform.
add_qgc_test(JsonResourceAuditTest LABELS Unit Utilities TIMEOUT ${QGC_TEST_TIMEOUT_EXTENDED})
