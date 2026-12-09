
cmake_minimum_required(VERSION 3.15)
project(runtimecore CXX)

# Ставим стандарт C++23, как в вашей инструкции
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_POLICY_VERSION_MINIMUM 3.10)
include(FetchContent)

set(BOOST_ENABLE_CMAKE ON)
set(BOOST_INCLUDE_LIBRARIES unordered)

FetchContent_Declare(
    Boost
    URL https://github.com/boostorg/boost/releases/download/boost-1.92.0/boost-1.92.0-cmake.tar.xz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

FetchContent_Declare(
    simdjson
    URL https://github.com/simdjson/simdjson/archive/refs/tags/v5.1.1.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

FetchContent_Declare(
    rapidjson
    URL https://github.com/Tencent/rapidjson/archive/refs/tags/v1.1.0.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR non_existent_dir
)

# Catch2 v2.13.10 (последняя header-only версия из ветки v2)
FetchContent_Declare(
    Catch2
    URL https://github.com/catchorg/Catch2/archive/refs/tags/v2.13.10.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR non_existent_dir
)
FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

FetchContent_MakeAvailable(Boost simdjson rapidjson Catch2 nlohmann_json)

# Общие модули логики (используются во всех таргетах)
set(CORE_LOGIC_SOURCES
    include/delta_cache.cpp
    include/detect.cpp
    include/helpers.cpp
    include/upsert_lite.cpp
)

if(WIN32)
    list(APPEND CORE_LOGIC_SOURCES include/tmpfs_win.cpp)
elseif(UNIX)
    list(APPEND CORE_LOGIC_SOURCES include/tmpfs_linux.cpp)
endif()

# --------------------------------------------------------------------
# 1. ОСНОВНАЯ ПРОГРАММА (runtimecore.exe)
# --------------------------------------------------------------------
add_executable(${PROJECT_NAME} src/main.cpp ${CORE_LOGIC_SOURCES})

target_include_directories(${PROJECT_NAME} PRIVATE 
    include
    ${rapidjson_SOURCE_DIR}/include
)

target_link_libraries(${PROJECT_NAME} PRIVATE Boost::unordered simdjson)

# --------------------------------------------------------------------
# 2. ЮНИТ-ТЕСТЫ (run_tests.exe)
# --------------------------------------------------------------------
add_executable(run_tests tests/unittests.cpp ${CORE_LOGIC_SOURCES})

target_include_directories(run_tests PRIVATE 
    include
    ${rapidjson_SOURCE_DIR}/include
    ${catch2_SOURCE_DIR}/single_include
)

target_link_libraries(run_tests PRIVATE Boost::unordered simdjson)

if(UNIX)
    target_compile_options(run_tests PRIVATE -O1 -g -fsanitize=address,undefined)
    target_link_options(run_tests PRIVATE -fsanitize=address,undefined)
else()
    target_compile_options(run_tests PRIVATE -O1 -g)
endif()

include(CTest)
enable_testing()
add_test(NAME R3E_UnitTests COMMAND run_tests)

# --------------------------------------------------------------------
# 3. БАЗОВЫЙ БЕНЧМАРК ЯДРА R3E (run_bench.exe)
# --------------------------------------------------------------------
add_executable(run_bench tests/bench_r3e.cpp ${CORE_LOGIC_SOURCES})

target_include_directories(run_bench PRIVATE 
    include
    ${rapidjson_SOURCE_DIR}/include
)

target_link_libraries(run_bench PRIVATE Boost::unordered simdjson)

if(MSVC)
    target_compile_options(run_bench PRIVATE /O2)
else()
    target_compile_options(run_bench PRIVATE -O3 -march=native)
endif()

# --------------------------------------------------------------------
# 4. ОБЩИЙ СТЕНД СРАВНЕНИЯ С НАИВНЫМ ПОДХОДОМ (run_nockout_bench.exe)
#    Макрос препроцессора: -DNOCKOUT_BENCH
# --------------------------------------------------------------------
add_executable(run_nockout_bench tests/bench_ablation.cpp ${CORE_LOGIC_SOURCES})

target_compile_definitions(run_nockout_bench PRIVATE NOCKOUT_BENCH)

target_include_directories(run_nockout_bench PRIVATE 
    include
    ${rapidjson_SOURCE_DIR}/include
)

target_link_libraries(run_nockout_bench PRIVATE Boost::unordered simdjson nlohmann_json::nlohmann_json)

if(MSVC)
    target_compile_options(run_nockout_bench PRIVATE /O2)
else()
    target_compile_options(run_nockout_bench PRIVATE -O3 -march=native)
endif()

# --------------------------------------------------------------------
# 5. ПОФАКТОРНЫЙ СТЕНД ОТКЛЮЧЕНИЯ ФИЧ (run_compare_bench.exe)
#    Макрос препроцессора: -DBENCH
# --------------------------------------------------------------------
add_executable(run_compare_bench tests/compare_bench.cpp ${CORE_LOGIC_SOURCES})

target_compile_definitions(run_compare_bench PRIVATE BENCH)

target_include_directories(run_compare_bench PRIVATE 
    include
    ${rapidjson_SOURCE_DIR}/include
)

target_link_libraries(run_compare_bench PRIVATE Boost::unordered simdjson nlohmann_json::nlohmann_json)
# --------------------------------------------------------------------
# 6. ПОТОКОВЫЙ СТЕНД (Open-Loop 10 000 events/sec: run_stream_bench.exe)
# --------------------------------------------------------------------
add_executable(run_stream_bench tests/stream_bench.cpp ${CORE_LOGIC_SOURCES})

target_compile_definitions(run_stream_bench PRIVATE STREAM_BENCH)

target_include_directories(run_stream_bench PRIVATE 
    include
    ${rapidjson_SOURCE_DIR}/include
)

target_link_libraries(run_stream_bench PRIVATE Boost::unordered simdjson nlohmann_json::nlohmann_json)

if(MSVC)
    target_compile_options(run_stream_bench PRIVATE /O2)
else()
    target_compile_options(run_stream_bench PRIVATE -O3 -march=native)
endif()

if(MSVC)
    target_compile_options(run_compare_bench PRIVATE /O2)
else()
    target_compile_options(run_compare_bench PRIVATE -O3 -march=native)
endif()