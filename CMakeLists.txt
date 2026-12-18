cmake_minimum_required(VERSION 4.0)
set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD "d0edc3af-4c50-42ea-a356-e2862fe7a444")

project(larness LANGUAGES C CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Build llama.cpp statically with native CPU SIMD (AVX2 / AVX_VNNI on i3-1215U)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_COMMON OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_SERVER OFF CACHE BOOL "" FORCE)
set(LLAMA_BUILD_APP OFF CACHE BOOL "" FORCE)
set(LLAMA_CURL OFF CACHE BOOL "" FORCE)
set(GGML_NATIVE ON CACHE BOOL "" FORCE)
set(GGML_OPENMP ON CACHE BOOL "" FORCE)

add_subdirectory(third_party/llama.cpp EXCLUDE_FROM_ALL)
find_package(CURL REQUIRED)

add_library(larness_core STATIC)
target_sources(larness_core
    PUBLIC
        FILE_SET CXX_MODULES FILES
            src/config.cppm
            src/sys.cppm
            src/tui.cppm
            src/json.cppm
            src/undo.cppm
            src/search.cppm
            src/memory.cppm
            src/probe.cppm
            src/shell.cppm
            src/tools.cppm
)
set_target_properties(larness_core PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    CXX_MODULE_STD ON
)
target_compile_options(larness_core PRIVATE
    -fcontracts
    -Wall
    -Wextra
    -Wpedantic
)
target_link_libraries(larness_core PUBLIC
    CURL::libcurl
    stdc++exp
)

add_library(larness_agent STATIC)
target_sources(larness_agent
    PUBLIC
        FILE_SET CXX_MODULES FILES
            src/llama_wrap.cppm
            src/llm.cppm
            src/agent.cppm
)
set_target_properties(larness_agent PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    CXX_MODULE_STD ON
)
target_compile_options(larness_agent PRIVATE
    -fcontracts
    -Wall
    -Wextra
    -Wpedantic
)
target_link_libraries(larness_agent PUBLIC
    larness_core
    llama
)

add_executable(larness
    src/main.cpp
)
set_target_properties(larness PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    CXX_MODULE_STD ON
)
target_compile_options(larness PRIVATE
    -fcontracts
    -Wall
    -Wextra
    -Wpedantic
)
target_link_libraries(larness PRIVATE
    larness_agent
)

enable_testing()
add_executable(larness_tests
    tests/test_larness.cpp
)
set_target_properties(larness_tests PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    CXX_MODULE_STD ON
)
target_compile_options(larness_tests PRIVATE
    -fcontracts
    -Wall
    -Wextra
    -Wpedantic
)
target_link_libraries(larness_tests PRIVATE
    larness_core
)
add_test(NAME larness_unit_tests COMMAND larness_tests)

add_executable(larness_agent_tests
    tests/test_agent.cpp
)
set_target_properties(larness_agent_tests PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    CXX_MODULE_STD ON
)
target_compile_options(larness_agent_tests PRIVATE
    -fcontracts
    -Wall
    -Wextra
    -Wpedantic
)
target_link_libraries(larness_agent_tests PRIVATE
    larness_agent
)
add_test(NAME larness_agent_protocol_tests COMMAND larness_agent_tests)

add_executable(larness_tui_tests
    tests/test_tui.cpp
)
set_target_properties(larness_tui_tests PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    CXX_MODULE_STD ON
)
target_compile_options(larness_tui_tests PRIVATE
    -fcontracts
    -Wall
    -Wextra
    -Wpedantic
)
target_link_libraries(larness_tui_tests PRIVATE
    larness_core
)
add_test(NAME larness_tui_render_tests COMMAND larness_tui_tests)
