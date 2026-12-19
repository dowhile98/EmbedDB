cmake_minimum_required(VERSION 3.16)
project(embeddb LANGUAGES C CXX)

option(EMBEDDB_BUILD_QUERY_INTERFACE "Build query-interface (activeRules, advancedQueries, schema, sort)" ON)
option(EMBEDDB_NO_STDLIB_MALLOC "Disable fallback to stdlib malloc/free (requires injected embedDBAllocator)" OFF)
option(EMBEDDB_NO_STDIO "Disable stdio/printf diagnostics for minimal MCU footprint" OFF)
option(EMBEDDB_PRINT_ERRORS "Enable EmbedDB printf error diagnostics" OFF)
option(EMBEDDB_BUILD_TESTS "Build and register EmbedDB core CTest unit suites" OFF)

set(EMBEDDB_CORE_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/embedDB/embedDB.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/spline/spline.c
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/EmbedDB-Utility/embedDBUtility.c
)

set(EMBEDDB_QUERY_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/query-interface/activeRules.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/query-interface/advancedQueries.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/query-interface/schema.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/query-interface/sort/sortWrapper.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/query-interface/sort/adaptive_sort.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/query-interface/sort/flash_minsort.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/query-interface/sort/flash_minsort_sublist.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/query-interface/sort/in_memory_sort.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/query-interface/sort/no_output_heap.c
)

add_library(embeddb STATIC ${EMBEDDB_CORE_SOURCES})
add_library(embeddb::embeddb ALIAS embeddb)

target_include_directories(embeddb PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/embedDB
    ${CMAKE_CURRENT_SOURCE_DIR}/src/spline
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/EmbedDB-Utility
)

if(EMBEDDB_BUILD_QUERY_INTERFACE)
    target_sources(embeddb PRIVATE ${EMBEDDB_QUERY_SOURCES})
    target_include_directories(embeddb PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/query-interface)
else()
    target_compile_definitions(embeddb PUBLIC EMBEDDB_DISABLE_ACTIVE_RULES)
endif()

if(EMBEDDB_NO_STDLIB_MALLOC)
    target_compile_definitions(embeddb PUBLIC EMBEDDB_NO_STDLIB_MALLOC)
endif()

if(EMBEDDB_NO_STDIO)
    target_compile_definitions(embeddb PUBLIC EMBEDDB_NO_STDIO)
endif()

if(EMBEDDB_PRINT_ERRORS AND NOT EMBEDDB_NO_STDIO)
    target_compile_definitions(embeddb PUBLIC PRINT_ERRORS)
endif()

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    if(EMBEDDB_BUILD_QUERY_INTERFACE)
        target_compile_options(embeddb PRIVATE -Wno-unused-variable -Wno-unused-but-set-variable -Wno-sign-compare -Wno-format)
    else()
        target_compile_options(embeddb PRIVATE -Wall -Wextra)
    endif()
endif()

if(EMBEDDB_BUILD_TESTS)
    include(CTest)
    enable_testing()

    add_library(embeddb_unity STATIC ${CMAKE_CURRENT_SOURCE_DIR}/lib/Unity-Desktop/src/unity.c)
    target_include_directories(embeddb_unity PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/lib/Unity-Desktop/src)

    function(embeddb_add_core_test TEST_NAME TEST_SRC)
        add_executable(${TEST_NAME} ${TEST_SRC})
        target_link_libraries(${TEST_NAME} PRIVATE embeddb embeddb_unity)
        add_test(NAME ${TEST_NAME} COMMAND ${TEST_NAME})
    endfunction()

    embeddb_add_core_test(test_embedDB_hardening ${CMAKE_CURRENT_SOURCE_DIR}/test/test_embedDB_hardening/test_embedDB_hardening.cpp)
    embeddb_add_core_test(test_embedDB_features ${CMAKE_CURRENT_SOURCE_DIR}/test/test_embedDB_features/test_embedDB_features.cpp)
    embeddb_add_core_test(test_embedDB_production ${CMAKE_CURRENT_SOURCE_DIR}/test/test_embedDB_production/test_embedDB_production.cpp)
endif()
