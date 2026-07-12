cmake_minimum_required(VERSION 3.20)
project(SkyPackExtractor VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "\${CMAKE_BINARY_DIR}/bin")

add_library(miniz STATIC
    third_party/miniz/miniz.c
    third_party/miniz/miniz_tdef.c
    third_party/miniz/miniz_tinfl.c
    third_party/miniz/miniz_zip.c
)
target_include_directories(miniz PUBLIC third_party/miniz)

add_library(sky_extractor_core STATIC cpp/src/core.cpp)
target_include_directories(sky_extractor_core PUBLIC cpp/include)
target_link_libraries(sky_extractor_core PUBLIC miniz bcrypt)
target_compile_definitions(sky_extractor_core PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)

add_executable(SkyPackExtractor WIN32 cpp/src/main.cpp)
target_link_libraries(SkyPackExtractor PRIVATE
    sky_extractor_core
    comctl32
    comdlg32
    shell32
    ole32
    uuid
    gdiplus
)
target_compile_definitions(SkyPackExtractor PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)

add_executable(sky_extractor_tests cpp/tests/core_tests.cpp)
target_link_libraries(sky_extractor_tests PRIVATE sky_extractor_core)
target_compile_definitions(sky_extractor_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN)

if(MSVC)
    target_compile_options(sky_extractor_core PRIVATE /W4 /permissive- /utf-8)
    target_compile_options(SkyPackExtractor PRIVATE /W4 /permissive- /utf-8)
    target_compile_options(sky_extractor_tests PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(sky_extractor_core PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(SkyPackExtractor PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(sky_extractor_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()

enable_testing()
add_test(NAME sky_extractor_tests COMMAND sky_extractor_tests)
